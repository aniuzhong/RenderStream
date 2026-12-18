#include "tick.h"
#include "tick_test_support.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

TEST_CASE("Tick emits deterministic frames on its executor") {
    auto io = std::make_shared<asio::io_context>();
    std::unique_ptr<rs::Tick> tick;
    ScopedIoRunner runner(io);
    tick = std::make_unique<rs::Tick>(*io, rs::Tick::Options{100.0});

    std::mutex mutex;
    std::condition_variable cv;
    std::vector<rs::TickFrame> frames;
    std::thread::id handler_thread;

    tick->SetFrameHandler([&](const rs::TickFrame& frame) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            frames.push_back(frame);
            handler_thread = std::this_thread::get_id();
        }
        cv.notify_all();
    });

    REQUIRE(tick->Start().has_value());
    REQUIRE(tick->IsRunning());
    {
        std::unique_lock<std::mutex> lock(mutex);
        REQUIRE(cv.wait_for(lock, 2s, [&] { return frames.size() >= 3; }));
    }
    tick->Stop();
    REQUIRE_FALSE(tick->IsRunning());
    runner.Stop();

    REQUIRE(frames.size() >= 3);
    for (std::size_t i = 0; i < 3; ++i) {
        REQUIRE(frames[i].index == i);
        REQUIRE(frames[i].t ==
                Catch::Approx(static_cast<double>(i) / 100.0).margin(1e-9));
        REQUIRE(frames[i].dt == Catch::Approx(0.01).margin(1e-9));
    }
    REQUIRE(handler_thread != std::this_thread::get_id());
}

TEST_CASE("Tick validates options and supports stop/restart") {
    auto io = std::make_shared<asio::io_context>();
    std::unique_ptr<rs::Tick> tick;
    ScopedIoRunner runner(io);

    {
        rs::Tick invalid(*io, rs::Tick::Options{0.0});
        const auto result = invalid.Start();
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error() == std::make_error_code(std::errc::invalid_argument));
    }

    tick = std::make_unique<rs::Tick>(*io, rs::Tick::Options{200.0});

    std::atomic<int> frame_count{0};
    tick->SetFrameHandler([&](const rs::TickFrame&) { ++frame_count; });

    REQUIRE(tick->Start().has_value());
    const auto duplicate = tick->Start();
    REQUIRE_FALSE(duplicate.has_value());
    REQUIRE(duplicate.error() ==
            std::make_error_code(std::errc::operation_in_progress));

    REQUIRE(WaitFor([&] { return frame_count.load() >= 1; }));
    tick->Stop();
    REQUIRE(WaitFor([&] { return !tick->IsRunning(); }));

    // Let the posted cancellation run before restarting.
    std::this_thread::sleep_for(20ms);
    const int before_restart = frame_count.load();
    REQUIRE(tick->Start().has_value());
    REQUIRE(WaitFor([&] { return frame_count.load() > before_restart + 1; }));
    tick->Stop();
    runner.Stop();
}
