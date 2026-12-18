#include "tick_link.h"
#include "tick_test_support.h"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

rs::TickLink::Options LinkOptions(uint16_t port, std::size_t max_pending = 16) {
    rs::TickLink::Options options;
    options.tick_port = port;
    options.connect_retry_delay = 20ms;
    options.max_pending_writes = max_pending;
    return options;
}

} // namespace

TEST_CASE("TickLink connects, sends requests, and reports protocol events") {
    MockTickServer server;
    auto io = std::make_shared<asio::io_context>();
    std::unique_ptr<rs::TickLink> link;
    ScopedIoRunner runner(io);

    link = std::make_unique<rs::TickLink>(*io, LinkOptions(server.Port()));

    std::mutex events_mutex;
    std::vector<rs::TickLink::Event> events;
    std::thread::id handler_thread;
    link->SetEventHandler([&](const rs::TickLink::Event& event) {
        std::lock_guard<std::mutex> lock(events_mutex);
        events.push_back(event);
        handler_thread = std::this_thread::get_id();
    });

    REQUIRE(link->Connect("127.0.0.1", 1).has_value());
    REQUIRE(link->IsConnected());

    rs::Request request;
    request.t = 1.25;
    request.scene = 3;
    request.cameras.resize(1);
    request.cameras[0].id = 9;
    REQUIRE(link->Send(request).has_value());

    REQUIRE(server.WaitForLines(1));
    const auto lines = server.Lines();
    REQUIRE(!lines.empty());
    const auto sent = nlohmann::json::parse(lines[0]);
    REQUIRE(sent["t"] == 1.25);
    REQUIRE(sent["scene"] == 3);
    REQUIRE(sent["cameras"][0]["id"] == 9);

    server.SendLine("not json");
    server.SendLine(R"({"type":"Status","text":"ready"})");
    server.SendLine(R"({"type":"Log","text":"hello"})");
    server.SendLine(R"({"type":"ProfilingData","entries":[{"name":"Frame Time","value":16.0}]})");
    server.SendLine(R"({"type":"FrameResponseData","tTracked":1.5,"camera":{"id":42,"x":1.0,"y":2.0,"z":3.0}})");

    auto has_event = [&](auto predicate) {
        std::lock_guard<std::mutex> lock(events_mutex);
        for (const auto& event : events) {
            if (predicate(event))
                return true;
        }
        return false;
    };

    REQUIRE(WaitFor([&] {
        return has_event([](const auto& e) {
                   return std::holds_alternative<rs::TickLink::StatusEvent>(e);
               }) &&
               has_event([](const auto& e) {
                   return std::holds_alternative<rs::TickLink::LogEvent>(e);
               }) &&
               has_event([](const auto& e) {
                   return std::holds_alternative<rs::TickLink::ProfilingEvent>(e);
               }) &&
               has_event([](const auto& e) {
                   return std::holds_alternative<rs::TickLink::FrameAckEvent>(e);
               });
    }));

    {
        std::lock_guard<std::mutex> lock(events_mutex);
        REQUIRE(handler_thread != std::this_thread::get_id());
        bool status_ok = false;
        bool log_ok = false;
        bool profiling_ok = false;
        bool ack_ok = false;
        for (const auto& event : events) {
            if (const auto* e = std::get_if<rs::TickLink::StatusEvent>(&event))
                status_ok = e->text == "ready";
            if (const auto* e = std::get_if<rs::TickLink::LogEvent>(&event))
                log_ok = e->text == "hello";
            if (const auto* e = std::get_if<rs::TickLink::ProfilingEvent>(&event))
                profiling_ok = e->json.find("ProfilingData") != std::string::npos;
            if (const auto* e = std::get_if<rs::TickLink::FrameAckEvent>(&event))
                ack_ok = e->ack.tTracked == 1.5 && e->ack.camera.id == 42;
        }
        REQUIRE(status_ok);
        REQUIRE(log_ok);
        REQUIRE(profiling_ok);
        REQUIRE(ack_ok);
    }

    link->Disconnect();
    REQUIRE(WaitFor([&] { return !link->IsConnected(); }));
}

TEST_CASE("TickLink reports connection loss and rejects sends afterwards") {
    MockTickServer server;
    auto io = std::make_shared<asio::io_context>();
    std::unique_ptr<rs::TickLink> link;
    ScopedIoRunner runner(io);

    link = std::make_unique<rs::TickLink>(*io, LinkOptions(server.Port()));

    std::mutex mutex;
    std::condition_variable cv;
    bool got_connection_event = false;
    link->SetEventHandler([&](const rs::TickLink::Event& event) {
        const auto* connection =
            std::get_if<rs::TickLink::ConnectionEvent>(&event);
        if (!connection)
            return;
        {
            std::lock_guard<std::mutex> lock(mutex);
            got_connection_event =
                connection->type ==
                    rs::TickLink::ConnectionEvent::Type::Disconnected ||
                connection->type ==
                    rs::TickLink::ConnectionEvent::Type::Error;
        }
        cv.notify_all();
    });

    REQUIRE(link->Connect("127.0.0.1", 1).has_value());
    REQUIRE(link->Send(rs::Request{}).has_value());
    REQUIRE(server.WaitForLines(1));

    server.CloseConnection();
    {
        std::unique_lock<std::mutex> lock(mutex);
        REQUIRE(cv.wait_for(lock, 2s, [&] { return got_connection_event; }));
    }
    REQUIRE(WaitFor([&] {
        return link->GetState() == rs::TickLink::State::Error;
    }));

    const auto sent = link->Send(rs::Request{});
    REQUIRE_FALSE(sent.has_value());
    REQUIRE(sent.error() == std::make_error_code(std::errc::not_connected));
}

TEST_CASE("TickLink validates arguments and reports connection failure") {
    MockTickServer server;
    auto io = std::make_shared<asio::io_context>();
    std::unique_ptr<rs::TickLink> invalid;
    std::unique_ptr<rs::TickLink> dead;
    std::unique_ptr<rs::TickLink> link;
    ScopedIoRunner runner(io);

    invalid = std::make_unique<rs::TickLink>(*io, LinkOptions(0));
    REQUIRE_FALSE(invalid->Connect("127.0.0.1", 1).has_value());
    REQUIRE(invalid->Connect("", 1).error() ==
            std::make_error_code(std::errc::invalid_argument));
    REQUIRE(invalid->Connect("127.0.0.1", 0).error() ==
            std::make_error_code(std::errc::invalid_argument));
    REQUIRE_FALSE(invalid->Send(rs::Request{}).has_value());

    const uint16_t dead_port = FindUnusedLocalPort();
    dead = std::make_unique<rs::TickLink>(*io, LinkOptions(dead_port));
    const auto failed = dead->Connect("127.0.0.1", 1);
    REQUIRE_FALSE(failed.has_value());
    REQUIRE(dead->GetState() == rs::TickLink::State::Error);

    link = std::make_unique<rs::TickLink>(*io, LinkOptions(server.Port()));
    REQUIRE(link->Connect("127.0.0.1", 1).has_value());
    REQUIRE(link->IsConnected());
    link->Disconnect();
    REQUIRE(WaitFor([&] {
        return link->GetState() == rs::TickLink::State::Disconnected;
    }));
}

TEST_CASE("TickLink rejects Connect from its own io_context thread") {
    MockTickServer server;
    auto io = std::make_shared<asio::io_context>();
    std::unique_ptr<rs::TickLink> link;
    ScopedIoRunner runner(io);

    link = std::make_unique<rs::TickLink>(*io, LinkOptions(server.Port()));

    std::atomic<bool> done{false};
    std::error_code error;
    asio::post(*io, [&] {
        auto result = link->Connect("127.0.0.1", 1);
        if (!result)
            error = result.error();
        done.store(true);
    });
    REQUIRE(WaitFor([&] { return done.load(); }));
    REQUIRE(error ==
            std::make_error_code(std::errc::operation_not_permitted));
}
