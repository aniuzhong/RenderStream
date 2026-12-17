#include "lan_announcer.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include "renderstream.hpp"
#include "utils/lan_net.h"

namespace rs {

struct LanAnnouncer::State {
    explicit State(asio::io_context& io)
        : socket(io)
        , timer(io)
    {}

    asio::ip::udp::socket socket;
    asio::steady_timer timer;
    std::vector<asio::ip::udp::endpoint> endpoints;
    std::string packet;
    bool running = false;
    uint64_t generation = 0;
    std::mutex mutex;
};

LanAnnouncer::LanAnnouncer(asio::io_context& io)
    : state_(std::make_shared<State>(io))
{}

LanAnnouncer::~LanAnnouncer() {
    Stop();
}

void LanAnnouncer::Start(uint16_t port, const std::string& hostname, const std::string& apis_json) {
    auto state = state_;
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->running)
        return;

    // Build the discovery packet
    Announcement announcement;
    announcement.version = kAnnouncementVersion;
    announcement.port    = port;
    announcement.name    = hostname;
    announcement.ip      = rs::utils::GetPrimaryLanIp();
    if (auto parsed = nlohmann::json::parse(apis_json); parsed.is_array()) {
        announcement.apis = parsed
            | std::views::filter([](const nlohmann::json& entry) { return entry.is_string(); })
            | std::views::transform([](const nlohmann::json& entry) { return entry.get<std::string>(); })
            | std::ranges::to<std::vector<std::string>>();
    }

    // Open UDP socket
    asio::error_code ec;
    state->socket.open(asio::ip::udp::v4(), ec);
    if (ec) {
        spdlog::error("LanAnnouncer: socket open failed: {}", ec.message());
        return;
    }

    // Enable broadcast
    state->socket.set_option(asio::ip::udp::socket::broadcast(true), ec);
    if (ec) {
        spdlog::error("LanAnnouncer: broadcast option failed: {}", ec.message());
        state->socket.close(ec);
        return;
    }

    // Build broadcast + directed endpoints
    state->endpoints.clear();
    state->endpoints.emplace_back(asio::ip::address_v4::broadcast(), port);
    for (const auto& bcast : rs::utils::BuildDirectedBroadcasts()) {
        asio::error_code addr_ec;
        auto addr = asio::ip::make_address_v4(bcast, addr_ec);
        if (!addr_ec)
            state->endpoints.emplace_back(addr, port);
    }

    state->packet = nlohmann::json(announcement).dump();

    spdlog::info("LanAnnouncer: hostname={} port={} endpoints={}",
                 hostname, port, state->endpoints.size());

    state->running = true;
    const uint64_t generation = ++state->generation;
    state->timer.expires_after(kAnnouncementInterval);
    std::weak_ptr<State> weak = state;
    state->timer.async_wait([weak, generation](const std::error_code& ec2) {
        if (auto locked = weak.lock())
            LanAnnouncer::OnTick(locked, generation, ec2);
    });
}

void LanAnnouncer::Stop() {
    auto state = state_;
    std::lock_guard<std::mutex> lock(state->mutex);
    if (!state->running)
        return;
    state->running = false;
    ++state->generation;
    state->timer.cancel();
    asio::error_code ec;
    state->socket.close(ec);
    state->endpoints.clear();
}

void LanAnnouncer::OnTick(const std::shared_ptr<State>& state, uint64_t generation,
                          const std::error_code& ec) {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (ec || !state->running || state->generation != generation)
        return;

    for (const auto& ep : state->endpoints) {
        asio::error_code send_ec;
        state->socket.send_to(asio::buffer(state->packet), ep, 0, send_ec);
    }

    if (state->running && state->generation == generation) {
        state->timer.expires_after(kAnnouncementInterval);
        std::weak_ptr<State> weak = state;
        state->timer.async_wait([weak, generation](const std::error_code& ec2) {
            if (auto locked = weak.lock())
                LanAnnouncer::OnTick(locked, generation, ec2);
        });
    }
}

} // namespace rs
