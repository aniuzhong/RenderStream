#include "http.h"

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <httplib.h>
#include <nlohmann/json.hpp>

namespace {

class LocalServer {
public:
    bool Start() {
        port_ = server.bind_to_any_port("127.0.0.1");
        if (port_ <= 0)
            return false;
        thread_ = std::thread([this] { server.listen_after_bind(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        return true;
    }

    ~LocalServer() {
        server.stop();
        if (thread_.joinable())
            thread_.join();
    }

    int Port() const { return port_; }
    httplib::Server server;

private:
    int port_ = 0;
    std::thread thread_;
};

} // namespace

TEST_CASE("HTTP data models serialize as expected") {
    rs::http::NodeInfo info;
    info.hostname = "node-a";
    info.virtual_screen = {1, 2, 3, 4};
    info.displays.push_back(rs::http::DisplayInfo{0, 10, 20, 30, 40, true, "DISPLAY1"});

    const auto info_json = nlohmann::json(info);
    REQUIRE(info_json["virtual_screen"]["w"] == 3);
    REQUIRE(info_json["displays"][0]["primary"] == true);
    const auto info_roundtrip = info_json.get<rs::http::NodeInfo>();
    REQUIRE(info_roundtrip.hostname == info.hostname);
    REQUIRE(info_roundtrip.displays[0].name == "DISPLAY1");

    rs::http::SessionStatus status;
    status.state = "idle";
    status.pipe_connected_at = 42;
    REQUIRE(nlohmann::json(status)["exit_code"].is_null());

    status.state = "launching";
    status.pid = 123;
    status.exit_code = 7;
    status.exited_at = 99;
    const auto status_roundtrip = nlohmann::json(status).get<rs::http::SessionStatus>();
    REQUIRE(status_roundtrip.state == "launching");
    REQUIRE(status_roundtrip.pid == 123);
    REQUIRE(status_roundtrip.exit_code == 7);
    REQUIRE(status_roundtrip.exited_at == 99);

    rs::http::LaunchRequest launch;
    launch.engine_exe = "UE.exe";
    launch.project = "Game.uproject";
    launch.map = "/Game/Main";
    launch.node_name = "node-a";
    launch.ndisplay = nlohmann::json{{"nodes", nlohmann::json::array()}};
    launch.streams = nlohmann::json::array({nlohmann::json{{"channel", "c"}}});
    const auto launch_roundtrip =
        nlohmann::json(launch).get<rs::http::LaunchRequest>();
    REQUIRE(launch_roundtrip.engine_exe == "UE.exe");
    REQUIRE(launch_roundtrip.ndisplay["nodes"].is_array());
    REQUIRE(launch_roundtrip.streams.size() == 1);
}

TEST_CASE("HTTP client calls REST endpoints") {
    LocalServer local;
    std::atomic<int> status_mode{0};
    std::atomic<int> killed_pid{0};
    std::mutex seen_mutex;
    std::string seen_project;
    rs::http::LaunchRequest seen_launch;

    local.server.Get(std::string(rs::http::kHealthPath),
        [](const httplib::Request&, httplib::Response& res) {
            res.set_content(nlohmann::json(rs::http::HealthResponse{"ok"}).dump(),
                            "application/json");
        });

    local.server.Get(std::string(rs::http::kNodeInfoPath),
        [](const httplib::Request&, httplib::Response& res) {
            rs::http::NodeInfo info;
            info.hostname = "node-http";
            info.virtual_screen = {1, 2, 3, 4};
            info.displays.push_back(
                rs::http::DisplayInfo{0, 10, 20, 30, 40, true, "DISPLAY1"});
            res.set_content(nlohmann::json(info).dump(), "application/json");
        });

    local.server.Get(std::string(rs::http::kUnrealListPath),
        [](const httplib::Request&, httplib::Response& res) {
            std::vector<rs::http::ProcessInfo> processes{
                rs::http::ProcessInfo{111},
                rs::http::ProcessInfo{222},
            };
            res.set_content(nlohmann::json(processes).dump(), "application/json");
        });

    local.server.Get(std::string(rs::http::kUnrealStatusPath),
        [&](const httplib::Request&, httplib::Response& res) {
            const int mode = status_mode.load();
            if (mode == 1) {
                res.set_content(R"({"error":"status unavailable"})", "application/json");
                return;
            }
            if (mode == 2) {
                res.set_content("not json", "application/json");
                return;
            }
            if (mode == 3) {
                res.status = 503;
                res.set_content(R"({"error":"service unavailable"})", "application/json");
                return;
            }

            rs::http::SessionStatus status;
            status.state = "launching";
            status.pid = 42;
            status.launched_at = 1000;
            status.pipe_connected_at = 0;
            status.exit_code.reset();
            status.exited_at = 0;
            res.set_content(nlohmann::json(status).dump(), "application/json");
        });

    local.server.Post(std::string(rs::http::kUnrealKillPath),
        [&](const httplib::Request& req, httplib::Response& res) {
            const auto kill = nlohmann::json::parse(req.body).get<rs::http::KillRequest>();
            killed_pid.store(kill.pid);
            res.set_content(nlohmann::json(rs::http::KillResponse{true}).dump(),
                            "application/json");
        });

    local.server.Get(std::string(rs::http::kRenderStreamSchemaPath),
        [&](const httplib::Request& req, httplib::Response& res) {
            {
                std::lock_guard<std::mutex> lock(seen_mutex);
                seen_project = req.get_param_value("project");
            }

            rs::schema schema;
            schema.engine_name = "test-engine";
            schema.channels = {"channel-a"};
            rs::scene scene;
            scene.name = "Main";
            scene.hash = 1234;
            rs::remote_parameter param;
            param.group = "group";
            param.display_name = "Number";
            param.key = "number.param";
            param.type = rs::param_type::number;
            param.defaults = rs::number_defaults{0.0f, 10.0f, 1.0f, 5.0f};
            scene.parameters.push_back(param);
            schema.scenes.push_back(scene);
            res.set_content(nlohmann::json(schema).dump(), "application/json");
        });

    local.server.Post(std::string(rs::http::kRenderStreamLaunchPath),
        [&](const httplib::Request& req, httplib::Response& res) {
            {
                std::lock_guard<std::mutex> lock(seen_mutex);
                seen_launch = nlohmann::json::parse(req.body).get<rs::http::LaunchRequest>();
            }
            res.set_content(nlohmann::json(rs::http::LaunchResponse{4321}).dump(),
                            "application/json");
        });

    REQUIRE(local.Start());
    const auto port = static_cast<uint16_t>(local.Port());

    {
        auto health = rs::http::GetHealth("127.0.0.1", port);
        REQUIRE(health.has_value());
        REQUIRE(health->status == "ok");
    }

    {
        auto info = rs::http::GetNodeInfo("127.0.0.1", port);
        REQUIRE(info.has_value());
        REQUIRE(info->hostname == "node-http");
        REQUIRE(info->virtual_screen.w == 3);
        REQUIRE(info->displays.size() == 1);
        REQUIRE(info->displays[0].primary);
    }

    {
        auto processes = rs::http::GetUnrealList("127.0.0.1", port);
        REQUIRE(processes.has_value());
        REQUIRE(processes->size() == 2);
        REQUIRE((*processes)[0].pid == 111);
        REQUIRE((*processes)[1].pid == 222);
    }

    {
        auto status = rs::http::GetUnrealStatus("127.0.0.1", port);
        REQUIRE(status.has_value());
        REQUIRE(status->state == "launching");
        REQUIRE(status->pid == 42);
        REQUIRE_FALSE(status->exit_code.has_value());
    }

    {
        auto killed = rs::http::KillUnreal("127.0.0.1", port, 777);
        REQUIRE(killed.has_value());
        REQUIRE(killed->success);
        REQUIRE(killed_pid.load() == 777);
    }

    {
        const std::string project = "D:/Unreal Projects/A&B=Test.uproject";
        auto schema = rs::http::GetRenderStreamSchema("127.0.0.1", port, project);
        REQUIRE(schema.has_value());
        REQUIRE(schema->engine_name == "test-engine");
        REQUIRE(schema->scenes.size() == 1);
        REQUIRE(schema->scenes[0].parameters.size() == 1);
        std::lock_guard<std::mutex> lock(seen_mutex);
        REQUIRE(seen_project == project);
    }

    {
        rs::http::LaunchRequest request;
        request.engine_exe = "UE.exe";
        request.project = "Game.uproject";
        request.map = "/Game/Main";
        request.node_name = "node-a";
        request.ndisplay = nlohmann::json{{"nodes", nlohmann::json::array()}};
        request.streams = nlohmann::json::array();

        auto launched = rs::http::LaunchRenderStream("127.0.0.1", port, request);
        REQUIRE(launched.has_value());
        REQUIRE(launched->pid == 4321);
        std::lock_guard<std::mutex> lock(seen_mutex);
        REQUIRE(seen_launch.engine_exe == "UE.exe");
        REQUIRE(seen_launch.node_name == "node-a");
        REQUIRE(seen_launch.ndisplay.contains("nodes"));
    }

    status_mode.store(1);
    {
        auto status = rs::http::GetUnrealStatus("127.0.0.1", port);
        REQUIRE_FALSE(status.has_value());
        REQUIRE(status.error().kind == rs::http::ErrorKind::ApiError);
        REQUIRE(status.error().message == "status unavailable");
    }

    status_mode.store(2);
    {
        auto status = rs::http::GetUnrealStatus("127.0.0.1", port);
        REQUIRE_FALSE(status.has_value());
        REQUIRE(status.error().kind == rs::http::ErrorKind::InvalidJson);
    }

    status_mode.store(3);
    {
        auto status = rs::http::GetUnrealStatus("127.0.0.1", port);
        REQUIRE_FALSE(status.has_value());
        REQUIRE(status.error().kind == rs::http::ErrorKind::HttpStatus);
        REQUIRE(status.error().http_status == 503);
    }

    {
        auto health = rs::http::GetHealth("127.0.0.1", 0);
        REQUIRE_FALSE(health.has_value());
        REQUIRE(health.error().kind == rs::http::ErrorKind::Network);
    }
}
