#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "renderstream.hpp"

namespace rs {
class Finder;
class TickSource;
}

class UnrealClusterImpl {
public:
    struct Error {
        std::error_code code;
        std::string     message;
    };

    struct UnrealNode {
        std::string name;
        std::string host;
    };

    struct LaunchNode {
        std::string host;
        std::string engine_exe;
        std::string project_path;
        std::string scene;
        std::string channel;
    };

    struct LaunchOptions {
        std::vector<LaunchNode> nodes;
    };

    enum class State {
        Created,
        Initialized,
        Running,
        Destroyed,
    };

    UnrealClusterImpl();
    ~UnrealClusterImpl();

    UnrealClusterImpl(const UnrealClusterImpl&) = delete;
    UnrealClusterImpl& operator=(const UnrealClusterImpl&) = delete;

    std::expected<void, Error> Initialize();
    std::expected<std::vector<UnrealNode>, Error> GetNodes() const;

    std::expected<rs::schema, Error>
    GetSchema(std::string_view host, std::string_view project_path) const;

    std::expected<void, Error> Start(const LaunchOptions& options);

    void Destroy() noexcept;

private:
    struct RunningNode {
        LaunchNode                      config;
        uint16_t                        http_port = 0;
        int                             pid = 0;
        uint32_t                        scene_index = 0;
        uint64_t                        schema_hash = 0;
        std::unique_ptr<rs::TickSource> tick_source;
    };

    static Error MakeError(std::errc code, std::string message);
    static bool IsActive(State state) {
        return state == State::Initialized || state == State::Running;
    }

    mutable std::mutex          mutex_;
    State                       state_ = State::Created;
    std::unique_ptr<rs::Finder> finder_;
    std::vector<RunningNode>    running_nodes_;
};
