#pragma once

#include <asio.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <variant>

#include "renderstream.hpp"

namespace rs {

// Single-node tick transport. It owns one TCP connection to a node's rs-dll
// but no timer and no clock timeline; Tick + ClusterDriver own scheduling.
class TickLink {
public:
    struct Options {
        uint16_t tick_port = kTickPort;
        std::chrono::milliseconds connect_retry_delay{1000};
        std::size_t max_pending_writes = 16;
    };

    struct FrameAckEvent {
        CameraResponseData ack;
    };
    struct StatusEvent {
        std::string text;
    };
    struct ProfilingEvent {
        std::string json;
    };
    struct LogEvent {
        std::string text;
    };
    struct ConnectionEvent {
        enum class Type {
            Disconnected,
            Error,
        };
        Type type = Type::Disconnected;
        std::error_code error;
    };

    using Event = std::variant<
        FrameAckEvent,
        StatusEvent,
        ProfilingEvent,
        LogEvent,
        ConnectionEvent>;
    using EventHandler = std::function<void(const Event&)>;

    enum class State {
        Disconnected,
        Connecting,
        Connected,
        Error,
    };

    explicit TickLink(asio::io_context& io);
    TickLink(asio::io_context& io, Options options);
    ~TickLink();

    TickLink(const TickLink&) = delete;
    TickLink& operator=(const TickLink&) = delete;

    void SetEventHandler(EventHandler handler);

    // Connects to host:tick_port, retrying up to retries times. Blocks until
    // the connection succeeds or all attempts fail. Must not be called from
    // the TickLink's io_context thread.
    std::expected<void, std::error_code> Connect(std::string_view host, int retries = 1);
    void Disconnect();

    // Serializes and queues one Request for this node. Thread-safe. Returns an
    // error on serialization failure, disconnected link, or queue overflow
    // (no frames are silently dropped).
    std::expected<void, std::error_code> Send(const Request& request);

    State GetState() const;
    bool IsConnected() const;

private:
    void BeginConnectOnIo(uint64_t generation);
    void BeginResolve(uint64_t generation);
    void OnResolve(uint64_t generation, const std::error_code& ec,
                   const asio::ip::tcp::resolver::results_type& results);
    void OnConnected(uint64_t generation, const std::error_code& ec);
    void OnConnectFailed(uint64_t generation, const std::error_code& ec);
    void BeginRead(uint64_t generation);
    void OnRead(uint64_t generation, const std::error_code& ec, std::size_t n);
    void BeginWrite(uint64_t generation);
    void OnWrite(uint64_t generation, const std::error_code& ec);
    void Fail(uint64_t generation, const std::error_code& ec,
              ConnectionEvent::Type type);
    void CancelOnIo();
    void EmitEvent(Event event);

    asio::io_context& io_;
    Options options_;
    asio::ip::tcp::socket socket_;
    asio::ip::tcp::resolver resolver_;
    asio::steady_timer retry_timer_;
    asio::streambuf recv_buf_;

    mutable std::mutex handler_mutex_;
    EventHandler handler_;

    std::atomic<State> state_{State::Disconnected};
    std::atomic<bool> connected_{false};
    std::atomic<uint64_t> generation_{0};

    std::string host_;
    int retries_ = 1;
    int attempts_made_ = 0;

    std::mutex connect_mutex_;
    std::condition_variable connect_cv_;
    bool connect_waiting_ = false;
    bool connect_done_ = false;
    std::error_code connect_error_;

    std::mutex send_mutex_;
    std::deque<std::shared_ptr<const std::string>> write_queue_;
    bool writing_ = false;
};

} // namespace rs
