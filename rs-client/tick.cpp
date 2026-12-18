#include "tick.h"

#include <chrono>
#include <cmath>
#include <utility>

namespace rs {

Tick::Tick(asio::io_context& io)
    : Tick(io, Options{}) {}

Tick::Tick(asio::io_context& io, Options options)
    : io_(io)
    , options_(options)
    , timer_(io) {}

Tick::~Tick() {
    running_.store(false);
    generation_.fetch_add(1);
    std::error_code ec;
    timer_.cancel(ec);
}

void Tick::SetFrameHandler(FrameHandler handler) {
    std::lock_guard<std::mutex> lock(handler_mutex_);
    handler_ = std::move(handler);
}

std::expected<void, std::error_code> Tick::Start() {
    if (!(std::isfinite(options_.fps) && options_.fps > 0.0))
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));

    bool expected = false;
    if (!running_.compare_exchange_strong(expected, true))
        return std::unexpected(std::make_error_code(std::errc::operation_in_progress));

    const uint64_t generation = generation_.fetch_add(1) + 1;
    try {
        asio::post(io_, [this, generation] { StartOnIo(generation); });
    } catch (...) {
        running_.store(false);
        return std::unexpected(
            std::make_error_code(std::errc::resource_unavailable_try_again));
    }

    return {};
}

void Tick::Stop() {
    running_.store(false);
    const uint64_t generation = generation_.fetch_add(1) + 1;
    if (io_.get_executor().running_in_this_thread()) {
        CancelOnIo();
        return;
    }

    try {
        asio::post(io_, [this, generation] {
            if (generation_.load() == generation)
                CancelOnIo();
        });
    } catch (...) {
    }
}

bool Tick::IsRunning() const {
    return running_.load();
}

void Tick::StartOnIo(uint64_t generation) {
    if (generation != generation_.load() || !running_.load())
        return;

    frame_index_ = 0;
    start_time_ = std::chrono::steady_clock::now();
    timer_.expires_at(start_time_);
    timer_.async_wait([this, generation](const std::error_code& ec) {
        OnTick(generation, ec);
    });
}

void Tick::OnTick(uint64_t generation, const std::error_code& ec) {
    if (ec)
        return;
    if (generation != generation_.load() || !running_.load())
        return;

    const double dt = 1.0 / options_.fps;
    const TickFrame frame{
        frame_index_,
        static_cast<double>(frame_index_) / options_.fps,
        dt,
    };

    FrameHandler handler;
    {
        std::lock_guard<std::mutex> lock(handler_mutex_);
        handler = handler_;
    }
    if (handler) {
        try {
            handler(frame);
        } catch (...) {
        }
    }

    if (generation != generation_.load() || !running_.load())
        return;

    ++frame_index_;
    using Clock = std::chrono::steady_clock;
    const auto next = start_time_ + std::chrono::duration_cast<Clock::duration>(
        std::chrono::duration<double>(static_cast<double>(frame_index_) / options_.fps));
    timer_.expires_at(next);
    timer_.async_wait([this, generation](const std::error_code& wait_ec) {
        OnTick(generation, wait_ec);
    });
}

void Tick::CancelOnIo() {
    std::error_code ec;
    timer_.cancel(ec);
}

} // namespace rs
