#pragma once

#include <asio.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include "renderstream.hpp"
#include "tick.h"
#include "tick_link.h"

namespace rs {

// Drives one logical cluster tick timeline and one TickLink per node.
// - The Tick clock is unique for the cluster.
// - Each node gets its own Request payload from the FrameBuilder, but the
//   driver always forces request.t to the current TickFrame::t.
// - Start/Connect installs a barrier: all nodes must connect before ticking.
// - Any node failure or send-queue overflow stops the whole cluster (fail-fast)
//   and is reported to the event handler with that node's id.
class ClusterDriver {
public:
    struct Node {
        std::string id;
        std::string host;
        uint16_t tick_port = kTickPort;
        int connect_retries = 1;
    };

    struct Options {
        Tick::Options tick{};
        std::chrono::milliseconds connect_retry_delay{1000};
        std::size_t max_pending_writes = 16;
    };

    struct Error {
        std::error_code code;
        std::string message;
    };

    enum class State {
        Created,
        Connecting,
        Connected,
        Running,
        Stopping,
        Stopped,
        Error,
    };

    enum class StopReason {
        Stopped,
        Error,
    };

    using FrameBuilder = std::function<void(
        const TickFrame& tick, std::string_view node_id, Request& request)>;
    using EventHandler = std::function<void(
        std::string_view node_id, const TickLink::Event& event)>;

    explicit ClusterDriver(std::vector<Node> nodes);
    ClusterDriver(std::vector<Node> nodes, Options options);
    ~ClusterDriver();

    ClusterDriver(const ClusterDriver&) = delete;
    ClusterDriver& operator=(const ClusterDriver&) = delete;

    void SetFrameBuilder(FrameBuilder builder);
    void SetEventHandler(EventHandler handler);

    // Connects every node. Returns only after all links are connected; on
    // failure all links are disconnected and the driver enters Error.
    std::expected<void, Error> Connect();

    // If not already connected, performs Connect() first (start barrier), then
    // starts the single cluster clock. Returns once ticking is scheduled.
    std::expected<void, Error> Start();

    // Stops ticking and closes all links. Safe to call from any thread,
    // including from the driver's event handler.
    void Stop();

    // Blocks until the driver stops or fails. Must not be called from the
    // driver's runtime thread.
    std::expected<StopReason, std::error_code> Wait();

    State GetState() const;
    Error last_error() const;

private:
    bool ValidateConfig(Error& error) const;
    std::expected<void, Error> StartTicking();
    void RunIo();
    void OnTick(const TickFrame& frame);
    void OnLinkEvent(std::size_t index, const TickLink::Event& event);
    void ForwardEvent(std::size_t index, const TickLink::Event& event);
    void FailOnIo(std::size_t index, std::error_code code, std::string message,
                  bool emit_connection_event);
    void TeardownOnIo();

    asio::io_context io_;
    asio::executor_work_guard<asio::io_context::executor_type> work_;
    std::vector<Node> nodes_;
    Options options_;
    Tick tick_;
    std::vector<std::unique_ptr<TickLink>> links_;
    std::thread thread_;

    mutable std::mutex callback_mutex_;
    FrameBuilder frame_builder_;
    EventHandler event_handler_;

    mutable std::mutex state_mutex_;
    std::condition_variable state_cv_;
    std::atomic<State> state_{State::Created};
    std::atomic<bool> stop_requested_{false};
    StopReason stop_reason_ = StopReason::Stopped;
    Error last_error_;
};

} // namespace rs
