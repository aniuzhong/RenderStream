#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

#include "renderstream.hpp"

namespace rs::http {

struct Options {
    std::chrono::milliseconds connect_timeout{3000};
    std::chrono::milliseconds read_timeout{5000};
};

enum class ErrorKind {
    Network,
    Timeout,
    HttpStatus,
    InvalidJson,
    ApiError,
};

struct Error {
    ErrorKind   kind = ErrorKind::Network;
    int         http_status = 0;
    std::string message;
};

template <typename T>
using Result = std::expected<T, Error>;

Result<HealthResponse>
GetHealth(std::string_view host, uint16_t port, Options options = Options{});

Result<NodeInfo>
GetNodeInfo(std::string_view host, uint16_t port, Options options = Options{});

Result<std::vector<ProcessInfo>>
GetUnrealList(std::string_view host, uint16_t port, Options options = Options{});

Result<SessionStatus>
GetUnrealStatus(std::string_view host, uint16_t port, Options options = Options{});

Result<KillResponse>
KillUnreal(std::string_view host, uint16_t port, int pid, Options options = Options{});

Result<rs::schema>
GetRenderStreamSchema(std::string_view host, uint16_t port, std::string_view project, Options options = Options{});

Result<LaunchResponse>
LaunchRenderStream(std::string_view host, uint16_t port, const LaunchRequest& request, Options options = Options{});

} // namespace rs::http
