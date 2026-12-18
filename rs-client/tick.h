#pragma once

#include <asio.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <mutex>
#include <system_error>

namespace rs {

struct TickFrame {
    uint64_t index = 0;
    double   t = 0.0;
    double   dt = 0.0;
};

// Cluster-wide frame clock. It owns only a timer on the supplied io_context;
// the owner of the io_context is responsible for running it.
class Tick {
public:
    struct Options {
        double fps = 60.0;
    };

    using FrameHandler = std::function<void(const TickFrame&)>;

    explicit Tick(asio::io_context& io);
    Tick(asio::io_context& io, Options options);
    ~Tick();

    Tick(const Tick&) = delete;
    Tick& operator=(const Tick&) = delete;

    void SetFrameHandler(FrameHandler handler);

    std::expected<void, std::error_code> Start();
    void Stop();
    bool IsRunning() const;

private:
    void StartOnIo(uint64_t generation);
    void OnTick(uint64_t generation, const std::error_code& ec);
    void CancelOnIo();

    asio::io_context& io_;
    Options options_;
    asio::steady_timer timer_;

    mutable std::mutex handler_mutex_;
    FrameHandler handler_;

    std::atomic<bool> running_{false};
    std::atomic<uint64_t> generation_{0};

    uint64_t frame_index_ = 0;
    std::chrono::steady_clock::time_point start_time_{};
};

} // namespace rs
