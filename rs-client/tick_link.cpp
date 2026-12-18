#include "tick_link.h"

#include <nlohmann/json.hpp>

#include <istream>
#include <utility>

namespace rs {

TickLink::TickLink(asio::io_context& io)
    : TickLink(io, Options{}) {}

TickLink::TickLink(asio::io_context& io, Options options)
    : io_(io)
    , options_(options)
    , socket_(io)
    , resolver_(io)
    , retry_timer_(io) {}

TickLink::~TickLink() {
    state_.store(State::Disconnected);
    connected_.store(false);
    generation_.fetch_add(1);
    // ClusterDriver joins its runtime thread before destroying links. Direct
    // cancellation is therefore safe here and also works when io_context has
    // already stopped.
    CancelOnIo();
}

void TickLink::SetEventHandler(EventHandler handler) {
    std::lock_guard<std::mutex> lock(handler_mutex_);
    handler_ = std::move(handler);
}

TickLink::State TickLink::GetState() const {
    return state_.load();
}

bool TickLink::IsConnected() const {
    return connected_.load();
}

std::expected<void, std::error_code> TickLink::Connect(std::string_view host, int retries) {
    if (io_.get_executor().running_in_this_thread())
        return std::unexpected(std::make_error_code(std::errc::operation_not_permitted));
    if (host.empty() || options_.tick_port == 0 || retries <= 0 ||
        options_.max_pending_writes == 0 || options_.connect_retry_delay.count() < 0) {
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }

    const State previous = state_.exchange(State::Connecting);
    if (previous == State::Connected || previous == State::Connecting) {
        state_.store(previous);
        return std::unexpected(std::make_error_code(std::errc::operation_in_progress));
    }

    host_ = std::string(host);
    retries_ = retries;
    attempts_made_ = 0;

    {
        std::lock_guard<std::mutex> lock(connect_mutex_);
        connect_waiting_ = true;
        connect_done_ = false;
        connect_error_.clear();
    }

    const uint64_t generation = generation_.fetch_add(1) + 1;
    try {
        asio::post(io_, [this, generation] {
            if (generation == generation_.load())
                BeginConnectOnIo(generation);
        });
    } catch (...) {
        const auto error =
            std::make_error_code(std::errc::resource_unavailable_try_again);
        state_.store(State::Error);
        std::lock_guard<std::mutex> lock(connect_mutex_);
        connect_error_ = error;
        connect_done_ = true;
        connect_waiting_ = false;
        return std::unexpected(error);
    }

    std::unique_lock<std::mutex> lock(connect_mutex_);
    connect_cv_.wait(lock, [this] { return connect_done_; });
    const std::error_code error = connect_error_;
    connect_waiting_ = false;
    lock.unlock();

    if (error)
        return std::unexpected(error);
    return {};
}

void TickLink::Disconnect() {
    state_.store(State::Disconnected);
    connected_.store(false);
    const uint64_t generation = generation_.fetch_add(1) + 1;
    if (io_.get_executor().running_in_this_thread()) {
        CancelOnIo();
        return;
    }

    try {
        asio::post(io_, [this, generation] {
            if (generation == generation_.load())
                CancelOnIo();
        });
    } catch (...) {
    }
}

std::expected<void, std::error_code> TickLink::Send(const Request& request) {
    if (state_.load() != State::Connected)
        return std::unexpected(std::make_error_code(std::errc::not_connected));

    std::string line;
    try {
        line = nlohmann::json(request).dump();
        line.push_back('\n');
    } catch (...) {
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }

    const uint64_t generation = generation_.load();
    bool start_write = false;
    {
        std::lock_guard<std::mutex> lock(send_mutex_);
        if (state_.load() != State::Connected)
            return std::unexpected(std::make_error_code(std::errc::not_connected));
        if (write_queue_.size() >= options_.max_pending_writes)
            return std::unexpected(std::make_error_code(std::errc::no_buffer_space));

        write_queue_.push_back(
            std::make_shared<const std::string>(std::move(line)));
        if (!writing_) {
            writing_ = true;
            start_write = true;
        }
    }

    if (start_write) {
        if (io_.get_executor().running_in_this_thread()) {
            BeginWrite(generation);
        } else {
            try {
                asio::post(io_, [this, generation] { BeginWrite(generation); });
            } catch (...) {
                return std::unexpected(
                    std::make_error_code(std::errc::resource_unavailable_try_again));
            }
        }
    }
    return {};
}

void TickLink::BeginConnectOnIo(uint64_t generation) {
    if (generation != generation_.load() || state_.load() != State::Connecting)
        return;

    std::error_code ec;
    resolver_.cancel();
    retry_timer_.cancel(ec);
    if (socket_.is_open()) {
        socket_.shutdown(asio::ip::tcp::socket::shutdown_both, ec);
        socket_.close(ec);
    }
    if (recv_buf_.size() > 0)
        recv_buf_.consume(recv_buf_.size());
    {
        std::lock_guard<std::mutex> lock(send_mutex_);
        write_queue_.clear();
        writing_ = false;
    }

    BeginResolve(generation);
}

void TickLink::BeginResolve(uint64_t generation) {
    if (generation != generation_.load() || state_.load() != State::Connecting)
        return;

    std::error_code ec;
    if (socket_.is_open())
        socket_.close(ec);

    const std::string service = std::to_string(options_.tick_port);
    resolver_.async_resolve(
        host_, service,
        [this, generation](
            const std::error_code& resolve_ec,
            const asio::ip::tcp::resolver::results_type& results) {
            OnResolve(generation, resolve_ec, results);
        });
}

void TickLink::OnResolve(
    uint64_t generation,
    const std::error_code& ec,
    const asio::ip::tcp::resolver::results_type& results) {
    if (generation != generation_.load() || state_.load() != State::Connecting)
        return;

    if (ec) {
        OnConnectFailed(generation, ec);
        return;
    }

    asio::async_connect(
        socket_, results,
        [this, generation](
            const std::error_code& connect_ec,
            const asio::ip::tcp::endpoint&) {
            OnConnected(generation, connect_ec);
        });
}

void TickLink::OnConnected(uint64_t generation, const std::error_code& ec) {
    if (generation != generation_.load() || state_.load() != State::Connecting)
        return;

    if (ec) {
        std::error_code close_ec;
        if (socket_.is_open())
            socket_.close(close_ec);
        OnConnectFailed(generation, ec);
        return;
    }

    state_.store(State::Connected);
    connected_.store(true);
    {
        std::lock_guard<std::mutex> lock(connect_mutex_);
        if (connect_waiting_) {
            connect_done_ = true;
            connect_error_.clear();
            connect_cv_.notify_all();
        }
    }

    BeginRead(generation);
}

void TickLink::OnConnectFailed(uint64_t generation, const std::error_code& ec) {
    if (generation != generation_.load() || state_.load() != State::Connecting)
        return;

    ++attempts_made_;
    if (attempts_made_ >= retries_) {
        state_.store(State::Error);
        connected_.store(false);
        std::lock_guard<std::mutex> lock(connect_mutex_);
        if (connect_waiting_) {
            connect_done_ = true;
            connect_error_ = ec
                ? ec
                : std::make_error_code(std::errc::host_unreachable);
            connect_cv_.notify_all();
        }
        return;
    }

    retry_timer_.expires_after(options_.connect_retry_delay);
    retry_timer_.async_wait([this, generation](const std::error_code& wait_ec) {
        if (wait_ec)
            return;
        if (generation != generation_.load() ||
            state_.load() != State::Connecting) {
            return;
        }
        BeginResolve(generation);
    });
}

void TickLink::BeginRead(uint64_t generation) {
    if (generation != generation_.load() || state_.load() != State::Connected)
        return;

    asio::async_read_until(
        socket_, recv_buf_, '\n',
        [this, generation](const std::error_code& ec, std::size_t n) {
            OnRead(generation, ec, n);
        });
}

void TickLink::OnRead(uint64_t generation, const std::error_code& ec, std::size_t) {
    if (generation != generation_.load() || state_.load() != State::Connected)
        return;

    if (ec) {
        if (ec == asio::error::operation_aborted)
            return;
        const auto type = ec == asio::error::eof
            ? ConnectionEvent::Type::Disconnected
            : ConnectionEvent::Type::Error;
        Fail(generation, ec, type);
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
                EmitEvent(Event{std::move(event)});
            } else if (type == "Status") {
                StatusEvent event;
                event.text = j.value("text", std::string{});
                EmitEvent(Event{std::move(event)});
            } else if (type == "ProfilingData") {
                ProfilingEvent event;
                event.json = line;
                EmitEvent(Event{std::move(event)});
            } else if (type == "Log") {
                LogEvent event;
                event.text = j.value("text", std::string{});
                EmitEvent(Event{std::move(event)});
            }
        } catch (...) {
        }
    }

    if (generation != generation_.load() || state_.load() != State::Connected)
        return;
    BeginRead(generation);
}

void TickLink::BeginWrite(uint64_t generation) {
    if (generation != generation_.load() || state_.load() != State::Connected)
        return;

    std::shared_ptr<const std::string> message;
    {
        std::lock_guard<std::mutex> lock(send_mutex_);
        if (write_queue_.empty()) {
            writing_ = false;
            return;
        }
        message = write_queue_.front();
        write_queue_.pop_front();
        writing_ = true;
    }

    asio::async_write(
        socket_, asio::buffer(*message),
        [this, generation, message](const std::error_code& ec, std::size_t) {
            OnWrite(generation, ec);
        });
}

void TickLink::OnWrite(uint64_t generation, const std::error_code& ec) {
    if (generation != generation_.load() || state_.load() != State::Connected)
        return;

    if (ec) {
        const auto type = ec == asio::error::eof
            ? ConnectionEvent::Type::Disconnected
            : ConnectionEvent::Type::Error;
        Fail(generation, ec, type);
        return;
    }

    BeginWrite(generation);
}

void TickLink::Fail(uint64_t generation, const std::error_code& ec,
                    ConnectionEvent::Type type) {
    if (generation != generation_.load())
        return;

    generation_.fetch_add(1);
    state_.store(State::Error);
    connected_.store(false);

    std::error_code close_ec;
    resolver_.cancel();
    retry_timer_.cancel(close_ec);
    if (socket_.is_open()) {
        socket_.shutdown(asio::ip::tcp::socket::shutdown_both, close_ec);
        socket_.close(close_ec);
    }
    {
        std::lock_guard<std::mutex> lock(send_mutex_);
        write_queue_.clear();
        writing_ = false;
    }
    {
        std::lock_guard<std::mutex> lock(connect_mutex_);
        if (connect_waiting_ && !connect_done_) {
            connect_done_ = true;
            connect_error_ = ec;
            connect_cv_.notify_all();
        }
    }

    ConnectionEvent event;
    event.type = type;
    event.error = ec;
    EmitEvent(Event{std::move(event)});
}

void TickLink::CancelOnIo() {
    std::error_code ec;
    resolver_.cancel();
    retry_timer_.cancel(ec);
    if (socket_.is_open()) {
        socket_.shutdown(asio::ip::tcp::socket::shutdown_both, ec);
        socket_.close(ec);
    }
    if (recv_buf_.size() > 0)
        recv_buf_.consume(recv_buf_.size());
    {
        std::lock_guard<std::mutex> lock(send_mutex_);
        write_queue_.clear();
        writing_ = false;
    }
    {
        std::lock_guard<std::mutex> lock(connect_mutex_);
        if (connect_waiting_ && !connect_done_) {
            connect_done_ = true;
            connect_error_ = std::make_error_code(std::errc::operation_canceled);
            connect_cv_.notify_all();
        }
    }
}

void TickLink::EmitEvent(Event event) {
    EventHandler handler;
    {
        std::lock_guard<std::mutex> lock(handler_mutex_);
        handler = handler_;
    }
    if (!handler)
        return;
    try {
        handler(event);
    } catch (...) {
    }
}

} // namespace rs
