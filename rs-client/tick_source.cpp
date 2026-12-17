#include "tick_source.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cmath>
#include <exception>
#include <istream>
#include <string>
#include <system_error>
#include <utility>

namespace rs {

namespace {

thread_local const TickSource* g_current_worker = nullptr;

constexpr auto kRetryDelay = std::chrono::seconds(1);

} // namespace

TickSource::TickSource()
    : TickSource(Options{}) {}

TickSource::TickSource(Options options)
    : options_(options) {}

TickSource::~TickSource() {
    if (IsWorkerThread()) {
        Stop();
        return;
    }
    Stop();
}

bool TickSource::IsWorkerThread() const {
    return g_current_worker == this;
}

void TickSource::JoinWorker() {
    std::lock_guard<std::mutex> lock(join_mutex_);
    if (worker_.joinable())
        worker_.join();
}

void TickSource::SetReason(InternalReason reason) {
    std::lock_guard<std::mutex> lock(result_mutex_);
    if (stop_reason_ == InternalReason::None)
        stop_reason_ = reason;
}

std::expected<void, std::error_code> TickSource::Connect(std::string_view host, int retries) {
    if (IsWorkerThread())
        return std::unexpected(std::make_error_code(std::errc::operation_not_permitted));
    if (host.empty() || options_.tick_port == 0 || retries <= 0)
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    if (state_.load() == State::Running || state_.load() == State::Stopping)
        return std::unexpected(std::make_error_code(std::errc::operation_in_progress));

    if (worker_.joinable())
        JoinWorker();

    std::error_code close_ec;
    if (socket_.is_open())
        socket_.close(close_ec);
    connected_.store(false);
    io_.restart();

    std::error_code last_error;
    const std::string service = std::to_string(options_.tick_port);

    for (int attempt = 0; attempt < retries; ++attempt) {
        if (attempt > 0)
            std::this_thread::sleep_for(kRetryDelay);

        std::error_code ec;
        asio::ip::tcp::resolver resolver(io_);
        auto endpoints = resolver.resolve(std::string(host), service, ec);
        if (!ec)
            asio::connect(socket_, endpoints, ec);

        if (!ec) {
            connected_.store(true);
            if (state_.load() == State::Error)
                state_.store(State::Stopped);
            return {};
        }

        last_error = ec;
        std::error_code close_error;
        if (socket_.is_open())
            socket_.close(close_error);
    }

    connected_.store(false);
    return std::unexpected(last_error);
}

void TickSource::Disconnect() {
    Stop();
}

void TickSource::SetRequestBuilder(RequestBuilder builder) {
    std::lock_guard<std::mutex> lock(config_mutex_);
    request_builder_ = std::move(builder);
}

void TickSource::SetEventHandler(EventHandler handler) {
    std::lock_guard<std::mutex> lock(config_mutex_);
    event_handler_ = std::move(handler);
}

std::expected<void, std::error_code> TickSource::Start() {
    return StartInternal(std::nullopt);
}

std::expected<void, std::error_code> TickSource::Start(std::chrono::milliseconds duration) {
    if (duration.count() < 0)
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    return StartInternal(duration);
}

std::expected<void, std::error_code>
TickSource::StartInternal(std::optional<std::chrono::milliseconds> duration) {
    if (IsWorkerThread())
        return std::unexpected(std::make_error_code(std::errc::operation_not_permitted));

    if (!(std::isfinite(options_.fps) && options_.fps > 0.0) || options_.tick_port == 0)
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));

    const auto current_state = state_.load();
    if (current_state == State::Running || current_state == State::Stopping)
        return std::unexpected(std::make_error_code(std::errc::operation_in_progress));

    if (worker_.joinable())
        JoinWorker();

    if (!connected_.load() || !socket_.is_open())
        return std::unexpected(std::make_error_code(std::errc::not_connected));

    {
        std::lock_guard<std::mutex> lock(result_mutex_);
        stop_reason_ = InternalReason::None;
    }

    const uint64_t generation = generation_.fetch_add(1) + 1;
    stop_requested_.store(false);
    t_ = 0.0;
    frame_seq_ = 0;
    writing_ = false;
    write_queue_.clear();
    connection_event_sent_ = false;
    if (recv_buf_.size() > 0)
        recv_buf_.consume(recv_buf_.size());

    // Drain any completion handlers left from a previous run; generation
    // checks make them no-ops before new operations are posted.
    io_.restart();
    try {
        io_.poll();
    } catch (...) {
    }
    io_.restart();

    tick_timer_.expires_after(std::chrono::seconds(0));
    BeginTick(generation);
    BeginRead(generation);
    if (duration) {
        deadline_timer_.expires_after(*duration);
        deadline_timer_.async_wait(
            [this, generation](const std::error_code& ec) {
                OnDeadline(generation, ec);
            });
    }

    state_.store(State::Running);
    try {
        worker_ = std::thread([this] { RunWorker(); });
    } catch (const std::system_error& e) {
        const auto error = e.code();
        stop_requested_.store(true);
        state_.store(State::Stopped);
        std::error_code ec;
        tick_timer_.cancel(ec);
        deadline_timer_.cancel(ec);
        if (socket_.is_open())
            socket_.close(ec);
        connected_.store(false);
        io_.restart();
        try {
            io_.poll();
        } catch (...) {
        }
        return std::unexpected(error);
    } catch (...) {
        stop_requested_.store(true);
        state_.store(State::Stopped);
        std::error_code ec;
        tick_timer_.cancel(ec);
        deadline_timer_.cancel(ec);
        if (socket_.is_open())
            socket_.close(ec);
        connected_.store(false);
        io_.restart();
        try {
            io_.poll();
        } catch (...) {
        }
        return std::unexpected(
            std::make_error_code(std::errc::resource_unavailable_try_again));
    }

    return {};
}

void TickSource::RunWorker() {
    g_current_worker = this;
    try {
        io_.run();
    } catch (...) {
        SetReason(InternalReason::Error);
        stop_requested_.store(true);
    }

    CancelAllOnWorker();
    connected_.store(false);
    {
        std::lock_guard<std::mutex> lock(result_mutex_);
        if (stop_reason_ == InternalReason::None)
            stop_reason_ = InternalReason::Stopped;
    }

    InternalReason reason;
    {
        std::lock_guard<std::mutex> lock(result_mutex_);
        reason = stop_reason_;
    }
    state_.store(reason == InternalReason::Error ? State::Error : State::Stopped);
    g_current_worker = nullptr;
}

void TickSource::Stop() {
    if (IsWorkerThread()) {
        SetReason(InternalReason::Stopped);
        stop_requested_.store(true);
        if (state_.load() == State::Running)
            state_.store(State::Stopping);

        const uint64_t generation = generation_.load();
        try {
            asio::post(io_, [this, generation] {
                if (generation == generation_.load())
                    CancelAllOnWorker();
            });
        } catch (...) {
        }
        return;
    }

    if (!worker_.joinable()) {
        std::error_code ec;
        if (socket_.is_open())
            socket_.close(ec);
        connected_.store(false);
        SetReason(InternalReason::Stopped);
        if (state_.load() != State::Error)
            state_.store(State::Stopped);
        return;
    }

    SetReason(InternalReason::Stopped);
    stop_requested_.store(true);
    if (state_.load() == State::Running)
        state_.store(State::Stopping);

    const uint64_t generation = generation_.load();
    try {
        asio::post(io_, [this, generation] {
            if (generation == generation_.load())
                CancelAllOnWorker();
        });
    } catch (...) {
    }

    JoinWorker();

    std::error_code ec;
    if (socket_.is_open())
        socket_.close(ec);
    connected_.store(false);
}

std::expected<TickSource::StopReason, std::error_code> TickSource::Wait() {
    if (IsWorkerThread())
        return std::unexpected(
            std::make_error_code(std::errc::resource_deadlock_would_occur));

    JoinWorker();

    InternalReason reason;
    {
        std::lock_guard<std::mutex> lock(result_mutex_);
        reason = stop_reason_;
    }

    switch (reason) {
    case InternalReason::Timeout:
        return StopReason::Timeout;
    case InternalReason::Error:
        return StopReason::Error;
    case InternalReason::Stopped:
    case InternalReason::None:
    default:
        return StopReason::Stopped;
    }
}

TickSource::State TickSource::GetState() const {
    return state_.load();
}

bool TickSource::Post(std::function<void()> fn) {
    if (!fn)
        return false;
    if (stop_requested_.load())
        return false;

    const auto current_state = state_.load();
    if (current_state != State::Running && current_state != State::Stopping)
        return false;

    const uint64_t generation = generation_.load();
    try {
        asio::post(io_, [this, generation, fn = std::move(fn)]() mutable {
            if (generation != generation_.load() || stop_requested_.load())
                return;
            try {
                fn();
            } catch (...) {
            }
        });
        return true;
    } catch (...) {
        return false;
    }
}

void TickSource::CancelAllOnWorker() {
    std::error_code ec;
    tick_timer_.cancel(ec);
    deadline_timer_.cancel(ec);
    if (socket_.is_open()) {
        socket_.cancel(ec);
        socket_.close(ec);
    }
    write_queue_.clear();
    writing_ = false;
}

void TickSource::FailOnWorker(const std::error_code& ec, ConnectionEvent::Type type) {
    SetReason(InternalReason::Error);
    stop_requested_.store(true);
    if (state_.load() == State::Running)
        state_.store(State::Stopping);

    if (!connection_event_sent_) {
        connection_event_sent_ = true;
        ConnectionEvent event;
        event.type = type;
        event.error = ec;
        EmitEvent(TickEvent{std::move(event)});
    }

    CancelAllOnWorker();
}

void TickSource::EmitEvent(TickEvent event) {
    EventHandler handler;
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        handler = event_handler_;
    }
    if (!handler)
        return;
    try {
        handler(event);
    } catch (...) {
    }
}

void TickSource::BeginTick(uint64_t generation) {
    if (generation != generation_.load() || stop_requested_.load())
        return;
    tick_timer_.async_wait(
        [this, generation](const std::error_code& ec) {
            OnTick(generation, ec);
        });
}

void TickSource::OnTick(uint64_t generation, const std::error_code& ec) {
    if (generation != generation_.load() || stop_requested_.load())
        return;
    if (ec)
        return;

    Request req;
    req.t = t_;

    RequestBuilder builder;
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        builder = request_builder_;
    }

    if (builder) {
        try {
            builder(t_, req);
        } catch (...) {
            FailOnWorker(std::make_error_code(std::errc::invalid_argument),
                         ConnectionEvent::Type::Error);
            return;
        }
    }

    if (stop_requested_.load() || generation != generation_.load())
        return;

    req.t = t_;

    try {
        const std::string line = nlohmann::json(req).dump() + "\n";
        write_queue_.push_back(std::make_shared<std::string>(line));
        if (!writing_)
            BeginWrite(generation);
    } catch (...) {
        FailOnWorker(std::make_error_code(std::errc::operation_not_supported),
                     ConnectionEvent::Type::Error);
        return;
    }

    t_ += 1.0 / options_.fps;
    ++frame_seq_;

    if (stop_requested_.load() || generation != generation_.load())
        return;

    using namespace std::chrono;
    const auto interval = duration_cast<nanoseconds>(duration<double>(1.0 / options_.fps));
    tick_timer_.expires_at(tick_timer_.expiry() + interval);
    BeginTick(generation);
}

void TickSource::BeginRead(uint64_t generation) {
    if (generation != generation_.load() || stop_requested_.load())
        return;
    asio::async_read_until(
        socket_, recv_buf_, '\n',
        [this, generation](const std::error_code& ec, size_t n) {
            OnRead(generation, ec, n);
        });
}

void TickSource::OnRead(uint64_t generation, const std::error_code& ec, size_t /*n*/) {
    if (generation != generation_.load() || stop_requested_.load())
        return;

    if (ec) {
        if (ec == asio::error::operation_aborted)
            return;
        const auto type = ec == asio::error::eof
            ? ConnectionEvent::Type::Disconnected
            : ConnectionEvent::Type::Error;
        FailOnWorker(ec, type);
        return;
    }

    std::istream is(&recv_buf_);
    std::string line;
    std::getline(is, line);

    if (!line.empty()) {
        try {
            auto j = nlohmann::json::parse(line);
            const std::string type = j.value("type", std::string{});
            if (type == "FrameResponseData") {
                FrameAckEvent event;
                event.ack = j.get<CameraResponseData>();
                EmitEvent(TickEvent{std::move(event)});
            } else if (type == "Status") {
                StatusEvent event;
                event.text = j.value("text", std::string{});
                EmitEvent(TickEvent{std::move(event)});
            } else if (type == "ProfilingData") {
                ProfilingEvent event;
                event.json = line;
                EmitEvent(TickEvent{std::move(event)});
            } else if (type == "Log") {
                LogEvent event;
                event.text = j.value("text", std::string{});
                EmitEvent(TickEvent{std::move(event)});
            }
        } catch (...) {
        }
    }

    if (stop_requested_.load() || generation != generation_.load())
        return;
    BeginRead(generation);
}

void TickSource::BeginWrite(uint64_t generation) {
    if (generation != generation_.load() || stop_requested_.load())
        return;
    if (writing_ || write_queue_.empty())
        return;

    writing_ = true;
    auto message = write_queue_.front();
    asio::async_write(
        socket_, asio::buffer(*message),
        [this, generation, message](const std::error_code& ec, size_t n) {
            OnWrite(generation, ec, n);
        });
}

void TickSource::OnWrite(uint64_t generation, const std::error_code& ec, size_t /*n*/) {
    if (generation != generation_.load())
        return;
    if (stop_requested_.load()) {
        writing_ = false;
        return;
    }
    if (ec) {
        writing_ = false;
        FailOnWorker(ec, ec == asio::error::eof
            ? ConnectionEvent::Type::Disconnected
            : ConnectionEvent::Type::Error);
        return;
    }

    writing_ = false;
    if (!write_queue_.empty())
        write_queue_.pop_front();
    if (!write_queue_.empty())
        BeginWrite(generation);
}

void TickSource::OnDeadline(uint64_t generation, const std::error_code& ec) {
    if (ec)
        return;
    if (generation != generation_.load() || stop_requested_.load())
        return;

    SetReason(InternalReason::Timeout);
    stop_requested_.store(true);
    if (state_.load() == State::Running)
        state_.store(State::Stopping);
    CancelAllOnWorker();
}

} // namespace rs
