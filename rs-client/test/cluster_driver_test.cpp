#include "cluster_driver.h"
#include "tick_test_support.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

rs::ClusterDriver::Options DriverOptions(double fps = 100.0) {
    rs::ClusterDriver::Options options;
    options.tick.fps = fps;
    options.connect_retry_delay = 20ms;
    return options;
}

rs::ClusterDriver::Node MakeNode(const std::string& id, uint16_t port) {
    rs::ClusterDriver::Node node;
    node.id = id;
    node.host = "127.0.0.1";
    node.tick_port = port;
    node.connect_retries = 1;
    return node;
}

void BuildNodeRequest(
    const rs::TickFrame&, std::string_view node_id, rs::Request& request) {
    // Deliberately wrong t to verify the driver enforces the cluster tick t.
    request.t = 999.0;
    request.scene = node_id == "node0" ? 1 : 2;
    CameraData camera{};
    camera.id = node_id == "node0" ? 10 : 20;
    camera.x = node_id == "node0" ? 1.0f : 2.0f;
    request.cameras = {camera};
}

} // namespace

TEST_CASE("ClusterDriver ticks all nodes with one timeline and per-node payloads") {
    MockTickServer server0;
    MockTickServer server1;

    rs::ClusterDriver driver(
        {MakeNode("node0", server0.Port()), MakeNode("node1", server1.Port())},
        DriverOptions());

    struct RecordedEvent {
        std::string node;
        std::string text;
    };
    std::mutex event_mutex;
    std::vector<RecordedEvent> events;

    driver.SetFrameBuilder(BuildNodeRequest);
    driver.SetEventHandler([&](std::string_view node_id,
                               const rs::TickLink::Event& event) {
        if (const auto* status =
                std::get_if<rs::TickLink::StatusEvent>(&event)) {
            std::lock_guard<std::mutex> lock(event_mutex);
            events.push_back({std::string(node_id), status->text});
        }
    });

    REQUIRE(driver.Start().has_value());
    REQUIRE(driver.GetState() == rs::ClusterDriver::State::Running);

    const auto duplicate = driver.Start();
    REQUIRE_FALSE(duplicate.has_value());
    REQUIRE(duplicate.error().code ==
            std::make_error_code(std::errc::operation_in_progress));

    REQUIRE(server0.WaitForLines(3));
    REQUIRE(server1.WaitForLines(3));

    const auto lines0 = server0.Lines();
    const auto lines1 = server1.Lines();
    REQUIRE(lines0.size() >= 3);
    REQUIRE(lines1.size() >= 3);
    for (std::size_t i = 0; i < 3; ++i) {
        const auto j0 = nlohmann::json::parse(lines0[i]);
        const auto j1 = nlohmann::json::parse(lines1[i]);
        const double expected_t = static_cast<double>(i) / 100.0;
        REQUIRE(j0["t"].get<double>() == Catch::Approx(expected_t).margin(1e-9));
        REQUIRE(j1["t"].get<double>() == Catch::Approx(expected_t).margin(1e-9));
        REQUIRE(j0["scene"] == 1);
        REQUIRE(j1["scene"] == 2);
        REQUIRE(j0["cameras"][0]["id"] == 10);
        REQUIRE(j1["cameras"][0]["id"] == 20);
        REQUIRE(j0["cameras"][0]["x"] == 1.0f);
        REQUIRE(j1["cameras"][0]["x"] == 2.0f);
    }

    server0.SendLine(R"({"type":"Status","text":"from-node0"})");
    server1.SendLine(R"({"type":"Status","text":"from-node1"})");
    REQUIRE(WaitFor([&] {
        std::lock_guard<std::mutex> lock(event_mutex);
        bool has0 = false;
        bool has1 = false;
        for (const auto& event : events) {
            if (event.node == "node0" && event.text == "from-node0")
                has0 = true;
            if (event.node == "node1" && event.text == "from-node1")
                has1 = true;
        }
        return has0 && has1;
    }));

    driver.Stop();
    const auto waited = driver.Wait();
    REQUIRE(waited.has_value());
    REQUIRE(*waited == rs::ClusterDriver::StopReason::Stopped);
    REQUIRE(driver.GetState() == rs::ClusterDriver::State::Stopped);
}

TEST_CASE("ClusterDriver start barrier requires all nodes to connect") {
    MockTickServer server0;
    const uint16_t dead_port = FindUnusedLocalPort();

    rs::ClusterDriver driver(
        {MakeNode("node0", server0.Port()), MakeNode("node1", dead_port)},
        DriverOptions());
    driver.SetFrameBuilder(BuildNodeRequest);

    const auto started = driver.Start();
    REQUIRE_FALSE(started.has_value());
    REQUIRE(started.error().code != std::error_code{});
    REQUIRE(started.error().message.find("node1") != std::string::npos);
    REQUIRE(started.error().message.find("connect failed") != std::string::npos);
    REQUIRE(driver.GetState() == rs::ClusterDriver::State::Error);

    const auto waited = driver.Wait();
    REQUIRE(waited.has_value());
    REQUIRE(*waited == rs::ClusterDriver::StopReason::Error);

    std::this_thread::sleep_for(50ms);
    REQUIRE(server0.Lines().empty());
}

TEST_CASE("ClusterDriver fails fast when a node disconnects") {
    MockTickServer server0;
    MockTickServer server1;

    rs::ClusterDriver driver(
        {MakeNode("node0", server0.Port()), MakeNode("node1", server1.Port())},
        DriverOptions());
    driver.SetFrameBuilder(BuildNodeRequest);

    std::mutex event_mutex;
    std::condition_variable event_cv;
    bool got_node1_connection_event = false;
    driver.SetEventHandler([&](std::string_view node_id,
                               const rs::TickLink::Event& event) {
        if (node_id != "node1")
            return;
        if (!std::holds_alternative<rs::TickLink::ConnectionEvent>(event))
            return;
        {
            std::lock_guard<std::mutex> lock(event_mutex);
            got_node1_connection_event = true;
        }
        event_cv.notify_all();
    });

    REQUIRE(driver.Start().has_value());
    REQUIRE(server0.WaitForLines(2));
    REQUIRE(server1.WaitForLines(2));

    server1.CloseConnection();
    {
        std::unique_lock<std::mutex> lock(event_mutex);
        REQUIRE(event_cv.wait_for(
            lock, 2s, [&] { return got_node1_connection_event; }));
    }

    const auto waited = driver.Wait();
    REQUIRE(waited.has_value());
    REQUIRE(*waited == rs::ClusterDriver::StopReason::Error);
    REQUIRE(driver.GetState() == rs::ClusterDriver::State::Error);

    const auto count_after_error = server0.Lines().size();
    std::this_thread::sleep_for(100ms);
    REQUIRE(server0.Lines().size() == count_after_error);
}

TEST_CASE("ClusterDriver supports Stop from an event handler") {
    MockTickServer server0;

    rs::ClusterDriver driver(
        {MakeNode("node0", server0.Port())}, DriverOptions());
    driver.SetFrameBuilder(BuildNodeRequest);

    rs::ClusterDriver* driver_ptr = &driver;
    std::atomic<int> stop_calls{0};
    driver.SetEventHandler([&](std::string_view,
                               const rs::TickLink::Event& event) {
        if (std::holds_alternative<rs::TickLink::StatusEvent>(event)) {
            ++stop_calls;
            driver_ptr->Stop();
        }
    });

    REQUIRE(driver.Start().has_value());
    REQUIRE(server0.WaitForLines(1));
    server0.SendLine(R"({"type":"Status","text":"stop-now"})");

    REQUIRE(WaitFor([&] { return stop_calls.load() == 1; }));
    const auto waited = driver.Wait();
    REQUIRE(waited.has_value());
    REQUIRE(*waited == rs::ClusterDriver::StopReason::Stopped);
    REQUIRE(driver.GetState() == rs::ClusterDriver::State::Stopped);
    REQUIRE(stop_calls.load() == 1);
}
