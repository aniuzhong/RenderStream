#include "finder.h"

#include <algorithm>
#include <nlohmann/json.hpp>

namespace rs {

Finder::Finder()
    : Finder(Options{}) {}

Finder::Finder(Options options)
    : options_(options) {}

Finder::~Finder() {
    Stop();
}

std::expected<void, std::error_code> Finder::Start() {
    std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
    if (running_.load())
        return {};

    if (options_.discovery_port == 0 || options_.node_ttl.count() <= 0)
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));

    std::error_code ec;
    io_.restart();

    socket_.open(asio::ip::udp::v4(), ec);
    if (ec)
        return std::unexpected(ec);

    socket_.set_option(asio::socket_base::reuse_address(true), ec);
    if (ec) {
        const auto err = ec;
        socket_.close(ec);
        return std::unexpected(err);
    }

    socket_.bind(asio::ip::udp::endpoint(asio::ip::udp::v4(), options_.discovery_port), ec);
    if (ec) {
        const auto err = ec;
        socket_.close(ec);
        return std::unexpected(err);
    }

    running_.store(true);
    BeginReceive();

    try {
        worker_ = std::thread([this] {
            try {
                io_.run();
            } catch (...) {
            }
        });
    } catch (const std::system_error& e) {
        running_.store(false);
        io_.stop();
        std::error_code close_ec;
        socket_.close(close_ec);
        io_.restart();
        io_.run();
        return std::unexpected(e.code());
    } catch (...) {
        running_.store(false);
        io_.stop();
        std::error_code close_ec;
        socket_.close(close_ec);
        io_.restart();
        io_.run();
        return std::unexpected(std::make_error_code(std::errc::resource_unavailable_try_again));
    }

    return {};
}

void Finder::Stop() {
    std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
    if (!running_.load() && !worker_.joinable()) {
        if (socket_.is_open()) {
            std::error_code ec;
            socket_.close(ec);
        }
        return;
    }

    running_.store(false);
    io_.stop();
    if (worker_.joinable())
        worker_.join();

    std::error_code ec;
    if (socket_.is_open())
        socket_.close(ec);

    io_.restart();
    try {
        io_.run();
    } catch (...) {
    }
}

void Finder::BeginReceive() {
    socket_.async_receive_from(
        asio::buffer(recv_buf_), sender_,
        [this](const std::error_code& ec, size_t n) {
            OnReceive(ec, n);
        });
}

void Finder::OnReceive(const std::error_code& ec, size_t n) {
    if (!running_.load())
        return;

    if (ec == asio::error::operation_aborted)
        return;

    if (ec) {
        if (running_.load())
            BeginReceive();
        return;
    }

    if (n > 0) {
        try {
            auto j = nlohmann::json::parse(recv_buf_.data(), recv_buf_.data() + n);
            Announcement announcement = j.get<Announcement>();
            if (!announcement.name.empty()) {
                if (announcement.ip.empty())
                    announcement.ip = sender_.address().to_string();

                const auto now = std::chrono::steady_clock::now();
                std::lock_guard<std::mutex> lock(mutex_);
                auto& entry = nodes_[announcement.name];
                entry.info = std::move(announcement);
                entry.last_seen = now;

                for (auto it = nodes_.begin(); it != nodes_.end();) {
                    if (now - it->second.last_seen > options_.node_ttl)
                        it = nodes_.erase(it);
                    else
                        ++it;
                }
            }
        } catch (...) {
        }
    }

    if (running_.load())
        BeginReceive();
}

std::vector<Announcement> Finder::Nodes() const {
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(mutex_);

    std::vector<Announcement> result;
    result.reserve(nodes_.size());
    for (const auto& [name, entry] : nodes_) {
        if (now - entry.last_seen <= options_.node_ttl)
            result.push_back(entry.info);
    }

    std::sort(result.begin(), result.end(),
        [](const Announcement& a, const Announcement& b) {
            return a.name < b.name;
        });
    return result;
}

} // namespace rs
