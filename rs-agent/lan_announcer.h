#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <system_error>

#include <asio.hpp>

namespace rs {

class LanAnnouncer {
public:
    explicit LanAnnouncer(asio::io_context& io);
    ~LanAnnouncer();
    LanAnnouncer(const LanAnnouncer&) = delete;
    LanAnnouncer& operator=(const LanAnnouncer&) = delete;

    void Start(uint16_t port, const std::string& hostname, const std::string& apis_json);
    void Stop();

private:
    struct State;

    static void OnTick(const std::shared_ptr<State>& state, uint64_t generation,
                       const std::error_code& ec);

    std::shared_ptr<State> state_;
};

} // namespace rs
