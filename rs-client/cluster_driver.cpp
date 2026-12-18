#include "cluster_driver.h"

#include <cmath>
#include <set>
#include <utility>

namespace rs {

ClusterDriver::ClusterDriver(std::vector<Node> nodes)
    : ClusterDriver(std::move(nodes), Options{}) {}

ClusterDriver::ClusterDriver(std::vector<Node> nodes, Options options)
    : io_()
    , work_(asio::make_work_guard(io_))
    , nodes_(std::move(nodes))
    , options_(options)
    , tick_(io_, options_.tick) {
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
        TickLink::Options link_options;
        link_options.tick_port = nodes_[i].tick_port;
        link_options.connect_retry_delay = options_.connect_retry_delay;
        link_options.max_pending_writes = options_.max_pending_writes;

        auto link = std::make_unique<TickLink>(io_, link_options);
        link->SetEventHandler([this, i](const TickLink::Event& event) {
            OnLinkEvent(i, event);
        });
        links_.push_back(std::move(link));
    }

    tick_.SetFrameHandler([this](const TickFrame& frame) { OnTick(frame); });
    thread_ = std::thread([this] { RunIo(); });
}

ClusterDriver::~ClusterDriver() {
    stop_requested_.store(true);
    work_.reset();
    io_.stop();
    if (thread_.joinable())
        thread_.join();
}

void ClusterDriver::SetFrameBuilder(FrameBuilder builder) {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    frame_builder_ = std::move(builder);
}

void ClusterDriver::SetEventHandler(EventHandler handler) {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    event_handler_ = std::move(handler);
}

ClusterDriver::State ClusterDriver::GetState() const {
    return state_.load();
}

ClusterDriver::Error ClusterDriver::last_error() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return last_error_;
}

bool ClusterDriver::ValidateConfig(Error& error) const {
    if (!(std::isfinite(options_.tick.fps) && options_.tick.fps > 0.0)) {
        error = Error{std::make_error_code(std::errc::invalid_argument),
                      "fps must be positive and finite"};
        return false;
    }
    if (options_.connect_retry_delay.count() < 0) {
        error = Error{std::make_error_code(std::errc::invalid_argument),
                      "connect retry delay must not be negative"};
        return false;
    }
    if (options_.max_pending_writes == 0) {
        error = Error{std::make_error_code(std::errc::invalid_argument),
                      "max pending writes must be greater than zero"};
        return false;
    }
    if (nodes_.empty() || links_.size() != nodes_.size()) {
        error = Error{std::make_error_code(std::errc::invalid_argument),
                      "cluster requires at least one node"};
        return false;
    }

    std::set<std::string> ids;
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
        const auto& node = nodes_[i];
        if (node.id.empty() || node.host.empty() || node.tick_port == 0 ||
            node.connect_retries <= 0) {
            error = Error{
                std::make_error_code(std::errc::invalid_argument),
                "node[" + std::to_string(i) + "] has invalid configuration",
            };
            return false;
        }
        if (!ids.insert(node.id).second) {
            error = Error{
                std::make_error_code(std::errc::invalid_argument),
                "duplicate node id: " + node.id,
            };
            return false;
        }
    }
    return true;
}

void ClusterDriver::RunIo() {
    try {
        io_.run();
    } catch (...) {
    }
}

std::expected<void, ClusterDriver::Error> ClusterDriver::Connect() {
    Error validation;
    if (!ValidateConfig(validation))
        return std::unexpected(std::move(validation));

    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        const State current = state_.load();
        if (current == State::Connected)
            return {};
        if (current != State::Created && current != State::Stopped &&
            current != State::Error) {
            return std::unexpected(Error{
                std::make_error_code(std::errc::operation_in_progress),
                "cluster driver cannot connect in its current state",
            });
        }
        stop_requested_.store(false);
        stop_reason_ = StopReason::Stopped;
        last_error_ = Error{};
        state_.store(State::Connecting);
    }

    for (std::size_t i = 0; i < links_.size(); ++i) {
        auto connected =
            links_[i]->Connect(nodes_[i].host, nodes_[i].connect_retries);
        if (!connected) {
            Error error{
                connected.error(),
                "node '" + nodes_[i].id + "' connect failed: " +
                    connected.error().message(),
            };
            for (auto& link : links_)
                link->Disconnect();
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                stop_requested_.store(true);
                stop_reason_ = StopReason::Error;
                last_error_ = error;
                state_.store(State::Error);
                state_cv_.notify_all();
            }
            return std::unexpected(std::move(error));
        }
    }

    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (stop_requested_.load() || state_.load() != State::Connecting) {
            return std::unexpected(Error{
                std::make_error_code(std::errc::operation_canceled),
                "cluster connect cancelled",
            });
        }
        state_.store(State::Connected);
    }
    return {};
}

std::expected<void, ClusterDriver::Error> ClusterDriver::Start() {
    Error validation;
    if (!ValidateConfig(validation))
        return std::unexpected(std::move(validation));

    const State current = state_.load();
    if (current == State::Created || current == State::Stopped ||
        current == State::Error) {
        auto connected = Connect();
        if (!connected)
            return connected;
    } else if (current == State::Connecting || current == State::Running ||
               current == State::Stopping) {
        return std::unexpected(Error{
            std::make_error_code(std::errc::operation_in_progress),
            "cluster driver is already running or connecting",
        });
    }

    return StartTicking();
}

std::expected<void, ClusterDriver::Error> ClusterDriver::StartTicking() {
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (state_.load() != State::Connected) {
            return std::unexpected(Error{
                std::make_error_code(std::errc::operation_in_progress),
                "cluster is not connected",
            });
        }
        stop_requested_.store(false);
        stop_reason_ = StopReason::Stopped;
        last_error_ = Error{};
        state_.store(State::Running);
    }

    auto started = tick_.Start();
    if (!started) {
        Error error{
            started.error(),
            "failed to start cluster tick: " + started.error().message(),
        };
        for (auto& link : links_)
            link->Disconnect();
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            stop_requested_.store(true);
            stop_reason_ = StopReason::Error;
            last_error_ = error;
            state_.store(State::Error);
            state_cv_.notify_all();
        }
        return std::unexpected(std::move(error));
    }
    return {};
}

void ClusterDriver::Stop() {
    const bool on_io = io_.get_executor().running_in_this_thread();
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        const State current = state_.load();
        if (current == State::Stopped || current == State::Error ||
            current == State::Stopping) {
            return;
        }
        stop_requested_.store(true);
        if (current == State::Created) {
            stop_reason_ = StopReason::Stopped;
            state_.store(State::Stopped);
            state_cv_.notify_all();
            return;
        }
        stop_reason_ = StopReason::Stopped;
        state_.store(State::Stopping);
    }

    if (on_io) {
        TeardownOnIo();
        return;
    }

    try {
        asio::post(io_, [this] { TeardownOnIo(); });
    } catch (...) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        state_.store(stop_reason_ == StopReason::Error
            ? State::Error
            : State::Stopped);
        state_cv_.notify_all();
    }
}

std::expected<ClusterDriver::StopReason, std::error_code> ClusterDriver::Wait() {
    if (io_.get_executor().running_in_this_thread()) {
        return std::unexpected(
            std::make_error_code(std::errc::operation_not_permitted));
    }

    std::unique_lock<std::mutex> lock(state_mutex_);
    const State current = state_.load();
    if (current == State::Running || current == State::Stopping ||
        current == State::Connecting) {
        state_cv_.wait(lock, [this] {
            const State state = state_.load();
            return state == State::Stopped || state == State::Error;
        });
    }
    return stop_reason_;
}

void ClusterDriver::OnTick(const TickFrame& frame) {
    if (state_.load() != State::Running || stop_requested_.load())
        return;

    FrameBuilder builder;
    {
        std::lock_guard<std::mutex> lock(callback_mutex_);
        builder = frame_builder_;
    }

    for (std::size_t i = 0; i < links_.size(); ++i) {
        if (state_.load() != State::Running || stop_requested_.load())
            return;

        Request request;
        if (builder) {
            try {
                builder(frame, nodes_[i].id, request);
            } catch (...) {
                FailOnIo(
                    i, std::make_error_code(std::errc::invalid_argument),
                    "node '" + nodes_[i].id + "' frame builder failed", true);
                return;
            }
        }

        request.t = frame.t;

        if (state_.load() != State::Running || stop_requested_.load())
            return;

        auto sent = links_[i]->Send(request);
        if (!sent) {
            std::error_code code = sent.error();
            FailOnIo(
                i, code,
                "node '" + nodes_[i].id + "' send failed: " + code.message(),
                true);
            return;
        }
    }
}

void ClusterDriver::OnLinkEvent(std::size_t index, const TickLink::Event& event) {
    if (const auto* connection =
            std::get_if<TickLink::ConnectionEvent>(&event)) {
        const State current = state_.load();
        if ((current == State::Running || current == State::Connected) &&
            (connection->type == TickLink::ConnectionEvent::Type::Disconnected ||
             connection->type == TickLink::ConnectionEvent::Type::Error)) {
            std::string message =
                "node '" + nodes_[index].id + "' " +
                (connection->type == TickLink::ConnectionEvent::Type::Disconnected
                     ? "disconnected"
                     : "error");
            if (connection->error)
                message += ": " + connection->error.message();
            FailOnIo(index, connection->error, std::move(message), false);
        }
    }

    ForwardEvent(index, event);
}

void ClusterDriver::ForwardEvent(
    std::size_t index, const TickLink::Event& event) {
    EventHandler handler;
    {
        std::lock_guard<std::mutex> lock(callback_mutex_);
        handler = event_handler_;
    }
    if (!handler)
        return;
    try {
        handler(nodes_[index].id, event);
    } catch (...) {
    }
}

void ClusterDriver::FailOnIo(
    std::size_t index, std::error_code code, std::string message,
    bool emit_connection_event) {
    const State initial = state_.load();
    if (initial != State::Running && initial != State::Connected)
        return;

    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        const State current = state_.load();
        if (current != State::Running && current != State::Connected)
            return;
        stop_requested_.store(true);
        stop_reason_ = StopReason::Error;
        last_error_ = Error{code, std::move(message)};
        state_.store(State::Stopping);
    }

    TeardownOnIo();

    if (emit_connection_event) {
        TickLink::ConnectionEvent event;
        event.type = TickLink::ConnectionEvent::Type::Error;
        event.error = code ? code
                           : std::make_error_code(std::errc::io_error);
        ForwardEvent(index, TickLink::Event{std::move(event)});
    }
}

void ClusterDriver::TeardownOnIo() {
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        const State current = state_.load();
        if (current == State::Stopped || current == State::Error)
            return;
        if (current != State::Stopping)
            state_.store(State::Stopping);
    }

    tick_.Stop();
    for (auto& link : links_)
        link->Disconnect();

    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        const State current = state_.load();
        if (current == State::Stopping || current == State::Connecting ||
            current == State::Connected || current == State::Running) {
            state_.store(stop_reason_ == StopReason::Error
                ? State::Error
                : State::Stopped);
            state_cv_.notify_all();
        }
    }
}

} // namespace rs
