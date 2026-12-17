#include "finder.h"

#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include <asio.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

using namespace std::chrono_literals;

namespace {

uint16_t PickFreeUdpPort() {
    asio::io_context io;
    asio::ip::udp::socket socket(
        io, asio::ip::udp::endpoint(asio::ip::udp::v4(), 0));
    return socket.local_endpoint().port();
}

void SendRaw(uint16_t port, const std::string& payload) {
    asio::io_context io;
    asio::ip::udp::socket socket(io, asio::ip::udp::v4());
    socket.send_to(asio::buffer(payload),
        asio::ip::udp::endpoint(asio::ip::address_v4::loopback(), port));
}

void SendAnnouncement(uint16_t port, const rs::Announcement& announcement) {
    SendRaw(port, nlohmann::json(announcement).dump());
}

template <typename Predicate>
bool WaitFor(Predicate predicate, std::chrono::milliseconds timeout = 1000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate())
            return true;
        std::this_thread::sleep_for(10ms);
    }
    return predicate();
}

} // namespace

TEST_CASE("Announcement JSON round trip") {
    rs::Announcement original;
    original.name = "node-a";
    original.ip   = "10.0.0.5";
    original.port = 9950;
    original.apis = {"unreal", "renderstream"};

    const nlohmann::json j = original;
    REQUIRE(j["ver"] == rs::kAnnouncementVersion);
    REQUIRE(j["port"] == 9950);

    const auto parsed = j.get<rs::Announcement>();
    REQUIRE(parsed.version == original.version);
    REQUIRE(parsed.name == original.name);
    REQUIRE(parsed.ip == original.ip);
    REQUIRE(parsed.port == original.port);
    REQUIRE(parsed.apis == original.apis);
}

TEST_CASE("Finder discovers, deduplicates and updates announcements") {
    const uint16_t port = PickFreeUdpPort();

    rs::Finder::Options options;
    options.discovery_port = port;
    options.node_ttl = 1000ms;

    rs::Finder finder(options);
    REQUIRE(finder.Start().has_value());

    rs::Announcement announcement;
    announcement.name = "node-a";
    announcement.ip   = "10.0.0.1";
    announcement.port = 9950;
    announcement.apis = {"unreal"};
    SendAnnouncement(port, announcement);

    REQUIRE(WaitFor([&] {
        return finder.Nodes().size() == 1;
    }));

    auto nodes = finder.Nodes();
    REQUIRE(nodes[0].name == "node-a");
    REQUIRE(nodes[0].ip == "10.0.0.1");
    REQUIRE(nodes[0].port == 9950);
    REQUIRE(nodes[0].apis == std::vector<std::string>{"unreal"});

    // Repeat and update the same node: still one entry with refreshed fields.
    announcement.ip   = "10.0.0.2";
    announcement.port = 9951;
    announcement.apis = {"renderstream"};
    SendAnnouncement(port, announcement);
    SendAnnouncement(port, announcement);

    REQUIRE(WaitFor([&] {
        const auto current = finder.Nodes();
        return current.size() == 1 && current[0].ip == "10.0.0.2";
    }));

    nodes = finder.Nodes();
    REQUIRE(nodes.size() == 1);
    REQUIRE(nodes[0].port == 9951);
    REQUIRE(nodes[0].apis == std::vector<std::string>{"renderstream"});

    // Invalid packets and announcements without a name are ignored.
    SendRaw(port, "not json");
    SendRaw(port, R"({"ver":1,"port":9952,"apis":[]})");
    std::this_thread::sleep_for(100ms);
    REQUIRE(finder.Nodes().size() == 1);

    // Missing ip falls back to the sender address.
    rs::Announcement no_ip;
    no_ip.name = "node-b";
    no_ip.port = 9953;
    SendAnnouncement(port, no_ip);

    REQUIRE(WaitFor([&] {
        const auto current = finder.Nodes();
        return current.size() == 2;
    }));

    nodes = finder.Nodes();
    REQUIRE(nodes[1].name == "node-b");
    REQUIRE(nodes[1].ip == "127.0.0.1");

    finder.Stop();
    finder.Stop();
}

TEST_CASE("Finder expires nodes after node_ttl") {
    const uint16_t port = PickFreeUdpPort();

    rs::Finder::Options options;
    options.discovery_port = port;
    options.node_ttl = 150ms;

    rs::Finder finder(options);
    REQUIRE(finder.Start().has_value());

    rs::Announcement announcement;
    announcement.name = "node-ttl";
    announcement.ip   = "10.0.0.9";
    announcement.port = 9960;
    SendAnnouncement(port, announcement);

    REQUIRE(WaitFor([&] {
        return finder.Nodes().size() == 1;
    }));

    std::this_thread::sleep_for(300ms);
    REQUIRE(finder.Nodes().empty());
}

TEST_CASE("Finder validates options and can restart") {
    {
        rs::Finder::Options options;
        options.discovery_port = 0;
        rs::Finder finder(options);
        const auto result = finder.Start();
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error() == std::make_error_code(std::errc::invalid_argument));
    }

    {
        rs::Finder::Options options;
        options.discovery_port = 0;
        options.node_ttl = 0ms;
        rs::Finder finder(options);
        REQUIRE_FALSE(finder.Start().has_value());
    }

    const uint16_t port = PickFreeUdpPort();
    rs::Finder::Options options;
    options.discovery_port = port;
    options.node_ttl = 1000ms;

    rs::Finder finder(options);
    REQUIRE(finder.Start().has_value());
    REQUIRE(finder.Start().has_value());
    finder.Stop();
    finder.Stop();

    REQUIRE(finder.Start().has_value());

    rs::Announcement announcement;
    announcement.name = "node-restart";
    announcement.ip   = "10.0.0.10";
    announcement.port = 9961;
    SendAnnouncement(port, announcement);

    REQUIRE(WaitFor([&] {
        return finder.Nodes().size() == 1;
    }));
    finder.Stop();
}
