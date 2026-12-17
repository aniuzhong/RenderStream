#include "http.h"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <cctype>
#include <exception>
#include <string>

namespace rs::http {

namespace {

struct RawResponse {
    int         status = 0;
    std::string body;
};

Error MakeError(ErrorKind kind, std::string message, int status = 0) {
    return Error{kind, status, std::move(message)};
}

std::string EncodeQueryValue(std::string_view value) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size());

    for (unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

Result<RawResponse> SendRequest(
    std::string_view host,
    uint16_t port,
    std::string_view path,
    const std::string* body,
    const Options& options) {
    if (host.empty() || port == 0)
        return std::unexpected(MakeError(ErrorKind::Network, "invalid endpoint"));

    try {
        httplib::Client client(std::string(host), static_cast<int>(port));
        client.set_connection_timeout(options.connect_timeout);
        client.set_read_timeout(options.read_timeout);

        httplib::Result response = body
            ? client.Post(std::string(path), *body, "application/json")
            : client.Get(std::string(path));

        if (!response) {
            const auto error = response.error();
            const auto kind = error == httplib::Error::ConnectionTimeout
                ? ErrorKind::Timeout
                : ErrorKind::Network;
            return std::unexpected(MakeError(kind, httplib::to_string(error)));
        }

        if (response->status != 200) {
            return std::unexpected(MakeError(
                ErrorKind::HttpStatus,
                "HTTP " + std::to_string(response->status) + ": " + response->body,
                response->status));
        }

        return RawResponse{response->status, response->body};
    } catch (const std::exception& e) {
        return std::unexpected(MakeError(ErrorKind::Network, e.what()));
    }
}

template <typename T>
Result<T> ParseResponse(const RawResponse& response) {
    try {
        auto j = nlohmann::json::parse(response.body);
        if (j.is_object()) {
            if (auto it = j.find("error"); it != j.end()) {
                std::string message = it->is_string() ? it->get<std::string>() : it->dump();
                return std::unexpected(MakeError(
                    ErrorKind::ApiError, std::move(message), response.status));
            }
        }
        return j.get<T>();
    } catch (const std::exception& e) {
        return std::unexpected(MakeError(
            ErrorKind::InvalidJson,
            std::string("invalid JSON response: ") + e.what(),
            response.status));
    }
}

} // namespace

Result<HealthResponse> GetHealth(
    std::string_view host, uint16_t port, Options options) {
    auto response = SendRequest(host, port, kHealthPath, nullptr, options);
    if (!response)
        return std::unexpected(response.error());
    return ParseResponse<HealthResponse>(*response);
}

Result<NodeInfo> GetNodeInfo(
    std::string_view host, uint16_t port, Options options) {
    auto response = SendRequest(host, port, kNodeInfoPath, nullptr, options);
    if (!response)
        return std::unexpected(response.error());
    return ParseResponse<NodeInfo>(*response);
}

Result<std::vector<ProcessInfo>> GetUnrealList(
    std::string_view host, uint16_t port, Options options) {
    auto response = SendRequest(host, port, kUnrealListPath, nullptr, options);
    if (!response)
        return std::unexpected(response.error());
    return ParseResponse<std::vector<ProcessInfo>>(*response);
}

Result<SessionStatus> GetUnrealStatus(
    std::string_view host, uint16_t port, Options options) {
    auto response = SendRequest(host, port, kUnrealStatusPath, nullptr, options);
    if (!response)
        return std::unexpected(response.error());
    return ParseResponse<SessionStatus>(*response);
}

Result<KillResponse> KillUnreal(
    std::string_view host, uint16_t port, int pid, Options options) {
    const std::string body = nlohmann::json(KillRequest{pid}).dump();
    auto response = SendRequest(host, port, kUnrealKillPath, &body, options);
    if (!response)
        return std::unexpected(response.error());
    return ParseResponse<KillResponse>(*response);
}

Result<rs::schema> GetRenderStreamSchema(
    std::string_view host, uint16_t port, std::string_view project,
    Options options) {
    std::string path(kRenderStreamSchemaPath);
    path += "?project=";
    path += EncodeQueryValue(project);

    auto response = SendRequest(host, port, path, nullptr, options);
    if (!response)
        return std::unexpected(response.error());
    return ParseResponse<rs::schema>(*response);
}

Result<LaunchResponse> LaunchRenderStream(
    std::string_view host, uint16_t port, const LaunchRequest& request,
    Options options) {
    const std::string body = nlohmann::json(request).dump();
    auto response = SendRequest(host, port, kRenderStreamLaunchPath, &body, options);
    if (!response)
        return std::unexpected(response.error());
    return ParseResponse<LaunchResponse>(*response);
}

} // namespace rs::http
