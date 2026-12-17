#include "http_server.h"

#include <filesystem>
#include <fstream>
#include <string_view>
#include <utility>
#include <vector>

#include <winsock2.h>
#include <Windows.h>

#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include "process_manager.h"
#include "pipe_server.h"
#include "renderstream.hpp"

#include "utils/encoding.h"
#include "utils/system.h"

namespace {

using request_handle_t = restinio::request_handle_t;

template <typename T>
auto json_response(const request_handle_t& req, const T& value) {
    auto body = nlohmann::json(value).dump();
    return req->create_response()
        .append_header(restinio::http_field::content_type, "application/json")
        .set_body(std::move(body))
        .done();
}

auto json_error(const request_handle_t& req, std::string_view message) {
    return json_response(req, nlohmann::json{{"error", std::string{message}}});
}

}  // namespace

HttpServer::HttpServer(asio::io_context& io, ProcessManager& pm, PipeServer& ps, int port)
    : io_(io)
    , pm_(pm)
    , ps_(ps)
    , port_(port)
{
    auto router = std::make_unique<router_t>();
    RegisterRoutes(*router);

    server_ = std::make_unique<server_t>(
        restinio::external_io_context(io_),
        restinio::server_settings_t<traits_t>{}
            .port(static_cast<std::uint16_t>(port))
            .address("0.0.0.0")
            .request_handler(std::move(router)));
}

HttpServer::~HttpServer() {
    Close();
}

void HttpServer::Open() {
    asio::post(io_, [this] { server_->open_sync(); });
}

void HttpServer::Close() {
    if (server_)
        server_->close_sync();
}

void HttpServer::RegisterRoutes(router_t& router) {
    using namespace restinio;

    // GET /api/health
    router.http_get(rs::http::kHealthPath,
        [](const request_handle_t& req, router::route_params_t) {
            const rs::http::HealthResponse health{"ok"};
            return json_response(req, health);
        });

    // GET /api/node/info
    router.http_get(rs::http::kNodeInfoPath,
        [](const request_handle_t& req, router::route_params_t) {
            rs::http::NodeInfo info;

            info.hostname = rs::utils::HostnameUtf8();

            info.virtual_screen.x = GetSystemMetrics(SM_XVIRTUALSCREEN);
            info.virtual_screen.y = GetSystemMetrics(SM_YVIRTUALSCREEN);
            info.virtual_screen.w = GetSystemMetrics(SM_CXVIRTUALSCREEN);
            info.virtual_screen.h = GetSystemMetrics(SM_CYVIRTUALSCREEN);

            EnumDisplayMonitors(nullptr, nullptr,
                [](HMONITOR hMon, HDC, LPRECT, LPARAM lParam) -> BOOL {
                    auto* displays = reinterpret_cast<std::vector<rs::http::DisplayInfo>*>(lParam);
                    MONITORINFOEXW mi{sizeof(mi)};
                    GetMonitorInfoW(hMon, &mi);
                    rs::http::DisplayInfo d;
                    d.index = static_cast<int>(displays->size());
                    d.x = mi.rcMonitor.left;
                    d.y = mi.rcMonitor.top;
                    d.w = mi.rcMonitor.right - mi.rcMonitor.left;
                    d.h = mi.rcMonitor.bottom - mi.rcMonitor.top;
                    d.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
                    d.name = rs::utils::wstring_to_utf8(mi.szDevice);
                    displays->push_back(std::move(d));
                    return TRUE;
                },
                reinterpret_cast<LPARAM>(&info.displays));

            return json_response(req, info);
        });

    // GET /api/unreal/list
    router.http_get(rs::http::kUnrealListPath,
        [this](const request_handle_t& req, router::route_params_t) {
            auto pids = pm_.List();
            std::vector<rs::http::ProcessInfo> processes;
            processes.reserve(pids.size());
            for (DWORD pid : pids)
                processes.push_back(rs::http::ProcessInfo{static_cast<int>(pid)});
            return json_response(req, processes);
        });

    // POST /api/unreal/kill
    router.http_post(rs::http::kUnrealKillPath,
        [this](const request_handle_t& req, router::route_params_t) {
            try {
                auto j = nlohmann::json::parse(req->body());
                const auto kill = j.get<rs::http::KillRequest>();
                if (kill.pid == 0) {
                    return json_error(req, "field 'pid' is required");
                }

                if (!pm_.Kill(static_cast<DWORD>(kill.pid))) {
                    return json_error(req, "not found or not tracked");
                }

                return json_response(req, rs::http::KillResponse{true});
            } catch (...) {
                return json_error(req, "invalid JSON body");
            }
        });

    // GET /api/unreal/status
    router.http_get(rs::http::kUnrealStatusPath,
        [this](const request_handle_t& req, router::route_params_t) {
            auto pids = pm_.List();
            rs::http::SessionStatus status;
            status.pipe_connected_at = ps_.LastConnectTime();

            if (pids.empty()) {
                status.state = "idle";
                status.pid = 0;
                status.launched_at = 0;
                if (pm_.LastExitCode()) {
                    status.exit_code = *pm_.LastExitCode();
                    status.exited_at = pm_.LastExitTimeMs();
                } else {
                    status.exit_code.reset();
                    status.exited_at = 0;
                }
            } else {
                status.pid = static_cast<int>(pids[0]);
                status.launched_at = pm_.GetLaunchTimeMs(pids[0]);
                status.state = ps_.LastConnectTime() > 0 ? "running" : "launching";
                status.exit_code.reset();
                status.exited_at = 0;
            }

            return json_response(req, status);
        });

    // GET /api/renderstream/schema
    router.http_get(rs::http::kRenderStreamSchemaPath,
        [](const request_handle_t& req, router::route_params_t) {
            auto params = restinio::try_parse_query<
                restinio::parse_query_traits::restinio_defaults>(
                req->header().query());
            if (!params) {
                return json_error(req, "'project' query param required");
            }

            auto project_param = params->get_param("project");
            if (!project_param || project_param->empty()) {
                return json_error(req, "'project' query param required");
            }
            std::string project{*project_param};

            spdlog::info("schema: project={}", project);

            auto sp = rs::schema_path(std::filesystem::path{
                rs::utils::utf8_to_wstring(project)});
            auto schema = rs::load_schema_file(sp);
            if (!schema) {
                return json_error(req, "schema not found");
            }

            return json_response(req, *schema);
        });

    // POST /api/renderstream/launch
    router.http_post(rs::http::kRenderStreamLaunchPath,
        [this](const request_handle_t& req, router::route_params_t) {
            try {
                auto j = nlohmann::json::parse(req->body());
                const auto launch = j.get<rs::http::LaunchRequest>();

                if (launch.engine_exe.empty() || launch.project.empty() || launch.map.empty()) {
                    return json_error(req, "engine_exe, project, map are required");
                }

                // Session guard: only one UE session at a time
                if (auto pids = pm_.List(); !pids.empty()) {
                    return json_response(req, nlohmann::json{
                        {"error", "session already active"},
                        {"pid", pids[0]}
                    });
                }

                // Atomically set pipe data BEFORE launching UE
                ps_.SetStreamData(nlohmann::json{{"streams", launch.streams}}.dump());
                spdlog::info("launch: pipe data set");

                const auto data_dir = rs::utils::AgentDataDir();
                const auto ndisplay_path = data_dir /
                    rs::utils::utf8_to_wstring(launch.node_name + ".ndisplay");

                // Write ndisplay config
                if (!launch.ndisplay.is_null()) {
                    std::filesystem::create_directories(data_dir);
                    std::ofstream of(ndisplay_path);
                    of << launch.ndisplay.dump(1, '\t');
                    spdlog::info("launch: wrote ndisplay config to {}", ndisplay_path.string());
                }

                // Build UE command line arguments
                std::wstring engine_exe_w = rs::utils::utf8_to_wstring(launch.engine_exe);
                std::wstring project_w = rs::utils::utf8_to_wstring(launch.project);

                std::wstring args;
                args += L"\"" + project_w + L"\"";
                args += L" " + rs::utils::utf8_to_wstring(launch.map);
                args += L" -game -log -dc_cluster"
                        L" -NOSCREENMESSAGES -nohmd -dc_dev_mono -forceres";
                args += L" -ExecCmds=\"r.SceneColorFormat 4\"";
                args += L" -dc_node=" + rs::utils::utf8_to_wstring(launch.node_name);
                args += L" -dc_cfg=\"" + ndisplay_path.wstring() + L"\"";
                args += L" -ini:Engine:[/Script/Engine.Engine]:GameViewportClientClassName=/Script/RenderStream.RenderStreamViewportClient";

                DWORD pid = pm_.Launch(engine_exe_w, args);

                if (pid != 0) {
                    spdlog::info("UE launched: pid={}", pid);
                    return json_response(req, rs::http::LaunchResponse{static_cast<int>(pid)});
                } else {
                    ps_.SetStreamData("{\"streams\":[]}");  // roll back
                    return json_error(req, "failed to start UE");
                }
            } catch (const nlohmann::json::exception&) {
                return json_error(req, "invalid JSON body");
            }
        });
}
