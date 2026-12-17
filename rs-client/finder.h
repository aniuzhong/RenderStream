#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <expected>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <vector>

#include <asio.hpp>

#include "renderstream.hpp"

namespace rs {

class Finder {
public:
    struct Options {
        uint16_t discovery_port = kDiscoveryPort;
        std::chrono::milliseconds node_ttl{kAnnouncementInterval * 10};
    };

    Finder();
    explicit Finder(Options options);
    ~Finder();

    Finder(const Finder&) = delete;
    Finder& operator=(const Finder&) = delete;

    std::expected<void, std::error_code> Start();
    void Stop();

    // Returns the currently available (not expired) nodes.
    std::vector<Announcement> Nodes() const;

private:
    struct Entry {
        Announcement info;
        std::chrono::steady_clock::time_point last_seen;
    };

    void BeginReceive();
    void OnReceive(const std::error_code& ec, size_t n);

    Options options_;

    asio::io_context io_;
    asio::ip::udp::socket socket_{io_};
    std::thread worker_;

    std::mutex lifecycle_mutex_;
    mutable std::mutex mutex_;
    std::unordered_map<std::string, Entry> nodes_;

    std::array<char, 2048> recv_buf_{};
    asio::ip::udp::endpoint sender_;
    std::atomic<bool> running_{false};
};

} // namespace rs
