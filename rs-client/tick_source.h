#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <variant>

#include <asio.hpp>

#include "renderstream.hpp"

namespace rs {

class TickSource {
public:
    struct Options {
        double   fps = 60.0;
        uint16_t tick_port = kTickPort;
    };

    enum class State {
        Stopped,
        Running,
        Stopping,
        Error,
    };

    enum class StopReason {
        Stopped,
        Timeout,
        Error,
    };

    using RequestBuilder = std::function<void(double t, Request& req)>;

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
        } type = Type::Disconnected;
        std::error_code error;
    };

    using TickEvent = std::variant<
        FrameAckEvent,
        StatusEvent,
        ProfilingEvent,
        LogEvent,
        ConnectionEvent>;

    using EventHandler = std::function<void(const TickEvent&)>;

    TickSource();
    explicit TickSource(Options options);
    ~TickSource();

    TickSource(const TickSource&) = delete;
    TickSource& operator=(const TickSource&) = delete;

    // Establishes the single TCP connection to rs-dll. Call before Start().
    std::expected<void, std::error_code> Connect(std::string_view host, int retries = 1);
    void Disconnect();

    // Callbacks should be configured before Start(). If changed later,
    // setters themselves are thread-safe and the new value is picked up on the
    // next callback invocation.
    void SetRequestBuilder(RequestBuilder builder);
    void SetEventHandler(EventHandler handler);

    // Starts the background tick worker. Non-blocking.
    std::expected<void, std::error_code> Start();

    // Starts and automatically stops after duration with StopReason::Timeout.
    std::expected<void, std::error_code> Start(std::chrono::milliseconds duration);

    // Thread-safe; safe to call from inside a callback.
    void Stop();

    // Blocks until the worker exits and returns why it stopped.
    // Must not be called from a TickSource callback/worker thread.
    std::expected<StopReason, std::error_code> Wait();

    State GetState() const;

    // Posts a state update to the tick worker thread.
    // Returns false if the source is not running or the task was rejected.
    bool Post(std::function<void()> fn);

private:
    enum class InternalReason {
        None,
        Stopped,
        Timeout,
        Error,
    };

    std::expected<void, std::error_code>
    StartInternal(std::optional<std::chrono::milliseconds> duration);

    void RunWorker();
    void BeginTick(uint64_t generation);
    void OnTick(uint64_t generation, const std::error_code& ec);
    void BeginRead(uint64_t generation);
    void OnRead(uint64_t generation, const std::error_code& ec, size_t n);
    void BeginWrite(uint64_t generation);
    void OnWrite(uint64_t generation, const std::error_code& ec, size_t n);
    void OnDeadline(uint64_t generation, const std::error_code& ec);

    void CancelAllOnWorker();
    void FailOnWorker(const std::error_code& ec, ConnectionEvent::Type type);
    void EmitEvent(TickEvent event);
    void SetReason(InternalReason reason);
    void JoinWorker();
    bool IsWorkerThread() const;

    Options options_;

    asio::io_context io_;
    asio::ip::tcp::socket socket_{io_};
    asio::streambuf recv_buf_;
    asio::steady_timer tick_timer_{io_};
    asio::steady_timer deadline_timer_{io_};
    std::thread worker_;

    std::mutex config_mutex_;
    RequestBuilder request_builder_;
    EventHandler event_handler_;

    mutable std::mutex result_mutex_;
    InternalReason stop_reason_ = InternalReason::None;

    std::mutex join_mutex_;
    std::atomic<State> state_{State::Stopped};
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> connected_{false};
    std::atomic<uint64_t> generation_{0};

    // Worker-thread owned state.
    double t_ = 0.0;
    uint64_t frame_seq_ = 0;
    bool writing_ = false;
    std::deque<std::shared_ptr<std::string>> write_queue_;
    bool connection_event_sent_ = false;
};

} // namespace rs
