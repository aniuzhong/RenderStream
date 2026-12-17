#include "UnrealCluster.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <istream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <asio.hpp>
#include <catch2/catch_test_macros.hpp>
#include <httplib.h>
#include <nlohmann/json.hpp>

#include "internal/NdisplayBuilder.h"
#include "renderstream.hpp"

using namespace std::chrono_literals;

namespace {

void SendAnnouncement(uint16_t port, const rs::Announcement& announcement) {
    asio::io_context io;
    asio::ip::udp::socket socket(io, asio::ip::udp::v4());
    const std::string payload = nlohmann::json(announcement).dump();
    socket.send_to(asio::buffer(payload),
        asio::ip::udp::endpoint(asio::ip::address_v4::loopback(), port));
}

rs::Announcement MakeNode(const char* name, const char* ip, uint16_t http_port,
                          std::vector<std::string> apis = {"unreal"}) {
    rs::Announcement announcement;
    announcement.name = name;
    announcement.ip = ip;
    announcement.port = http_port;
    announcement.apis = std::move(apis);
    return announcement;
}

void SendRepeatedly(std::vector<rs::Announcement> nodes,
                    std::atomic<bool>& stop) {
    while (!stop.load()) {
        for (const auto& node : nodes)
            SendAnnouncement(rs::kDiscoveryPort, node);
        std::this_thread::sleep_for(20ms);
    }
}

const UnrealNode* FindNode(const UnrealNode* nodes, uint32_t count,
                           const std::string& name) {
    for (uint32_t i = 0; i < count; ++i) {
        if (name == nodes[i].name)
            return &nodes[i];
    }
    return nullptr;
}

template <size_t N>
void SetString(char (&dst)[N], const char* value) {
    std::snprintf(dst, N, "%s", value);
}

class MockSchemaServer {
public:
    MockSchemaServer() {
        server_.Get("/api/renderstream/schema",
            [](const httplib::Request& req, httplib::Response& res) {
                const std::string project = req.get_param_value("project");
                if (project == "missing") {
                    res.set_content(R"({"error":"schema not found"})",
                                    "application/json");
                    return;
                }
                if (project == "overflow") {
                    rs::schema big;
                    for (int i = 0; i < 33; ++i)
                        big.channels.push_back("channel" + std::to_string(i));
                    res.set_content(nlohmann::json(big).dump(), "application/json");
                    return;
                }

                rs::schema schema;
                schema.channels = {"camera0", "camera1"};
                rs::scene scene;
                scene.name = "Main";
                scene.hash = 1234;
                schema.scenes.push_back(scene);
                schema.default_scene_index = 0;
                res.set_content(nlohmann::json(schema).dump(), "application/json");
            });

        server_.Post("/api/renderstream/launch",
            [this](const httplib::Request& req, httplib::Response& res) {
                std::lock_guard<std::mutex> lock(mutex_);
                launch_requests_.push_back(nlohmann::json::parse(req.body));
                const int pid = 1000 + static_cast<int>(launch_requests_.size());
                res.set_content(nlohmann::json(rs::http::LaunchResponse{pid}).dump(),
                                "application/json");
            });

        server_.Post("/api/unreal/kill",
            [](const httplib::Request&, httplib::Response& res) {
                res.set_content(nlohmann::json(rs::http::KillResponse{true}).dump(),
                                "application/json");
            });

        port_ = server_.bind_to_any_port("127.0.0.1");
        if (port_ > 0)
            thread_ = std::thread([this] { server_.listen_after_bind(); });
        std::this_thread::sleep_for(20ms);
    }

    ~MockSchemaServer() {
        server_.stop();
        if (thread_.joinable())
            thread_.join();
    }

    bool Started() const { return port_ > 0; }
    uint16_t Port() const { return static_cast<uint16_t>(port_); }

    std::vector<nlohmann::json> LaunchRequests() {
        std::lock_guard<std::mutex> lock(mutex_);
        return launch_requests_;
    }

private:
    httplib::Server server_;
    std::thread      thread_;
    int              port_ = 0;
    std::mutex       mutex_;
    std::vector<nlohmann::json> launch_requests_;
};

class MockTickServer {
public:
    MockTickServer() : acceptor_(io_) {
        std::error_code ec;
        acceptor_.open(asio::ip::tcp::v4(), ec);
        acceptor_.set_option(asio::socket_base::reuse_address(true), ec);
        acceptor_.bind(
            asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), rs::kTickPort), ec);
        if (!ec)
            acceptor_.listen(asio::socket_base::max_listen_connections, ec);
        started_ = !ec;
        if (started_) {
            BeginAccept();
            thread_ = std::thread([this] { io_.run(); });
        }
    }

    ~MockTickServer() {
        Stop();
    }

    bool Started() const { return started_; }

    void Stop() {
        io_.stop();
        if (thread_.joinable())
            thread_.join();
        std::error_code ec;
        if (acceptor_.is_open())
            acceptor_.close(ec);
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& socket : sockets_) {
            if (socket->is_open())
                socket->close(ec);
        }
        sockets_.clear();
    }

    bool WaitForLines(size_t count, std::chrono::milliseconds timeout = 2000ms) {
        std::unique_lock<std::mutex> lock(mutex_);
        return cv_.wait_for(lock, timeout, [&] { return lines_.size() >= count; });
    }

    std::vector<std::string> Lines() {
        std::lock_guard<std::mutex> lock(mutex_);
        return lines_;
    }

private:
    void BeginAccept() {
        auto socket = std::make_shared<asio::ip::tcp::socket>(io_);
        acceptor_.async_accept(
            *socket,
            [this, socket](const std::error_code& ec) {
                if (ec)
                    return;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    sockets_.push_back(socket);
                }
                BeginRead(socket);
                BeginAccept();
            });
    }

    void BeginRead(const std::shared_ptr<asio::ip::tcp::socket>& socket) {
        auto buffer = std::make_shared<asio::streambuf>();
        asio::async_read_until(
            *socket, *buffer, '\n',
            [this, socket, buffer](const std::error_code& ec, size_t) {
                if (ec)
                    return;
                std::istream is(buffer.get());
                std::string line;
                std::getline(is, line);
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    lines_.push_back(line);
                }
                cv_.notify_all();
                BeginRead(socket);
            });
    }

    asio::io_context io_;
    asio::ip::tcp::acceptor acceptor_;
    std::thread thread_;
    bool started_ = false;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<std::shared_ptr<asio::ip::tcp::socket>> sockets_;
    std::vector<std::string> lines_;
};

} // namespace

TEST_CASE("UnrealCluster C API initializes and returns discovered nodes") {
    UnrealCluster* cluster = unreal_cluster_create();
    REQUIRE(cluster != nullptr);

    UnrealNode nodes[16]{};
    uint32_t count = 0;
    REQUIRE(unreal_cluster_get_nodes(cluster, nodes, 16, &count) == 0);
    REQUIRE(count == 0);
    REQUIRE(unreal_cluster_last_error(cluster)[0] != '\0');

    std::atomic<bool> stop_sender{false};
    std::thread sender([&] {
        SendRepeatedly({
            MakeNode("cluster-test-node-a", "10.0.0.1", 9601,
                     {"unreal", "renderstream"}),
            MakeNode("cluster-test-node-b", "10.0.0.2", 9602, {"unreal"}),
        }, stop_sender);
    });

    const int initialized = unreal_cluster_initialize(cluster);
    stop_sender.store(true);
    sender.join();

    REQUIRE(initialized == 1);
    REQUIRE(unreal_cluster_last_error(cluster)[0] == '\0');

    // Count query with a null output array.
    uint32_t required = 0;
    REQUIRE(unreal_cluster_get_nodes(cluster, nullptr, 0, &required) == 1);
    REQUIRE(required >= 2);

    REQUIRE(unreal_cluster_get_nodes(cluster, nodes, 16, &count) == 1);
    const UnrealNode* a = FindNode(nodes, count, "cluster-test-node-a");
    const UnrealNode* b = FindNode(nodes, count, "cluster-test-node-b");
    REQUIRE(a != nullptr);
    REQUIRE(b != nullptr);
    REQUIRE(std::string(a->host) == "10.0.0.1");
    REQUIRE(std::string(b->host) == "10.0.0.2");

    // Buffer too small.
    UnrealNode small[1]{};
    uint32_t needed = 0;
    REQUIRE(unreal_cluster_get_nodes(cluster, small, 1, &needed) == 0);
    REQUIRE(needed >= 2);
    REQUIRE(unreal_cluster_last_error(cluster)[0] != '\0');

    // Repeated initialization is rejected.
    REQUIRE(unreal_cluster_initialize(cluster) == 0);
    REQUIRE(unreal_cluster_last_error(cluster)[0] != '\0');

    unreal_cluster_destroy(cluster);
}

TEST_CASE("UnrealCluster C API gets project schema") {
    MockSchemaServer server;
    REQUIRE(server.Started());

    UnrealCluster* cluster = unreal_cluster_create();
    REQUIRE(cluster != nullptr);

    std::atomic<bool> stop_sender{false};
    std::thread sender([&] {
        SendRepeatedly({
            MakeNode("cluster-schema-test-node", "127.0.0.1", server.Port()),
        }, stop_sender);
    });
    REQUIRE(unreal_cluster_initialize(cluster) == 1);
    stop_sender.store(true);
    sender.join();

    UnrealNode nodes[16]{};
    uint32_t count = 0;
    REQUIRE(unreal_cluster_get_nodes(cluster, nodes, 16, &count) == 1);
    const UnrealNode* node = FindNode(nodes, count, "cluster-schema-test-node");
    REQUIRE(node != nullptr);

    UProjectSchema schema{};
    REQUIRE(unreal_cluster_get_schema(
        cluster, node->host, "D:/Projects/MyGame.uproject", &schema) == 1);
    REQUIRE(schema.channel_count == 2);
    REQUIRE(std::string(schema.channels[0]) == "camera0");
    REQUIRE(std::string(schema.channels[1]) == "camera1");
    REQUIRE(schema.scene_count == 1);
    REQUIRE(std::string(schema.scenes[0]) == "Main");

    // Unknown node must fail and zero out the output.
    schema.channel_count = 99;
    REQUIRE(unreal_cluster_get_schema(
        cluster, "10.99.99.99", "D:/Projects/MyGame.uproject", &schema) == 0);
    REQUIRE(schema.channel_count == 0);
    REQUIRE(unreal_cluster_last_error(cluster)[0] != '\0');

    // Server-side schema error is reported through last_error.
    REQUIRE(unreal_cluster_get_schema(
        cluster, node->host, "missing", &schema) == 0);
    REQUIRE(std::string(unreal_cluster_last_error(cluster)).find("schema not found")
            != std::string::npos);

    // Overflow of fixed capacity is rejected instead of truncated.
    REQUIRE(unreal_cluster_get_schema(
        cluster, node->host, "overflow", &schema) == 0);
    REQUIRE(std::string(unreal_cluster_last_error(cluster)).find("too many channels")
            != std::string::npos);

    // Null argument protection.
    REQUIRE(unreal_cluster_get_schema(cluster, nullptr, "project", &schema) == 0);
    REQUIRE(unreal_cluster_get_schema(cluster, node->host, nullptr, &schema) == 0);
    REQUIRE(unreal_cluster_get_schema(cluster, node->host, "project", nullptr) == 0);

    unreal_cluster_destroy(cluster);
}

TEST_CASE("UnrealCluster C API start validates launch options") {
    MockSchemaServer server;
    REQUIRE(server.Started());

    UnrealCluster* cluster = unreal_cluster_create();
    REQUIRE(cluster != nullptr);

    std::atomic<bool> stop_sender{false};
    std::thread sender([&] {
        SendRepeatedly({
            MakeNode("cluster-launch-test-node", "127.0.0.1", server.Port()),
        }, stop_sender);
    });
    REQUIRE(unreal_cluster_initialize(cluster) == 1);
    stop_sender.store(true);
    sender.join();

    auto make_options = [] {
        UnrealClusterLaunchOptions options{};
        options.node_count = 1;
        auto& row = options.nodes[0];
        SetString(row.host, "127.0.0.1");
        SetString(row.engine_exe, "UE.exe");
        SetString(row.project_path, "D:/Projects/MyGame.uproject");
        SetString(row.scene, "Main");
        SetString(row.channel, "camera0");
        return options;
    };

    REQUIRE(unreal_cluster_start(cluster, nullptr) == 0);

    {
        auto options = make_options();
        options.node_count = 0;
        REQUIRE(unreal_cluster_start(cluster, &options) == 0);
        REQUIRE(std::string(unreal_cluster_last_error(cluster)).find("node count")
                != std::string::npos);
    }

    {
        auto options = make_options();
        options.node_count = UNREAL_CLUSTER_MAX_NODES + 1;
        REQUIRE(unreal_cluster_start(cluster, &options) == 0);
        REQUIRE(std::string(unreal_cluster_last_error(cluster)).find("node count")
                != std::string::npos);
    }

    {
        auto options = make_options();
        options.nodes[0].channel[0] = '\0';
        REQUIRE(unreal_cluster_start(cluster, &options) == 0);
        REQUIRE(std::string(unreal_cluster_last_error(cluster)).find("empty required field")
                != std::string::npos);
    }

    {
        auto options = make_options();
        options.node_count = 2;
        options.nodes[1] = options.nodes[0];
        REQUIRE(unreal_cluster_start(cluster, &options) == 0);
        REQUIRE(std::string(unreal_cluster_last_error(cluster)).find("duplicate launch host")
                != std::string::npos);
    }

    {
        auto options = make_options();
        SetString(options.nodes[0].host, "10.99.99.99");
        REQUIRE(unreal_cluster_start(cluster, &options) == 0);
        REQUIRE(std::string(unreal_cluster_last_error(cluster)).find("not found")
                != std::string::npos);
    }

    {
        auto options = make_options();
        SetString(options.nodes[0].channel, "camera9");
        REQUIRE(unreal_cluster_start(cluster, &options) == 0);
        REQUIRE(std::string(unreal_cluster_last_error(cluster)).find("channel 'camera9' not found")
                != std::string::npos);
    }

    {
        auto options = make_options();
        SetString(options.nodes[0].scene, "Missing");
        REQUIRE(unreal_cluster_start(cluster, &options) == 0);
        REQUIRE(std::string(unreal_cluster_last_error(cluster)).find("scene 'Missing' not found")
                != std::string::npos);
    }

    {
        auto options = make_options();
        SetString(options.nodes[0].project_path, "missing");
        REQUIRE(unreal_cluster_start(cluster, &options) == 0);
        REQUIRE(std::string(unreal_cluster_last_error(cluster)).find("schema not found")
                != std::string::npos);
    }

    unreal_cluster_destroy(cluster);
}

TEST_CASE("NdisplayBuilder builds fixed one and two node plans") {
    const auto one = BuildNdisplayPlan({
        NdisplayTarget{"node0", "10.0.0.1", "camera0"},
    });
    REQUIRE(one.has_value());
    REQUIRE(one->ndisplay["nDisplay"]["cluster"]["nodes"].size() == 1);
    REQUIRE(one->ndisplay["nDisplay"]["cluster"]["nodes"].contains("node0"));
    REQUIRE(one->streams.size() == 1);
    REQUIRE(one->streams[0]["name"] == "vp0");
    REQUIRE(one->streams[0]["channel"] == "camera0");

    const auto same_channel = BuildNdisplayPlan({
        NdisplayTarget{"node0", "10.0.0.1", "camera0"},
        NdisplayTarget{"node1", "10.0.0.2", "camera0"},
    });
    REQUIRE(same_channel.has_value());
    REQUIRE(same_channel->ndisplay["nDisplay"]["cluster"]["nodes"].size() == 2);
    REQUIRE(same_channel->streams.size() == 1);
    REQUIRE(same_channel->streams[0]["name"] == "vp0");
    REQUIRE(same_channel->node_streams.size() == 2);
    for (const auto& node_streams : same_channel->node_streams) {
        REQUIRE(node_streams.size() == 1);
        REQUIRE(node_streams[0]["name"] == "vp0");
        REQUIRE(node_streams[0]["channel"] == "camera0");
    }

    const auto different_channels = BuildNdisplayPlan({
        NdisplayTarget{"node0", "10.0.0.1", "camera0"},
        NdisplayTarget{"node1", "10.0.0.2", "camera1"},
    });
    REQUIRE(different_channels.has_value());
    REQUIRE(different_channels->streams.size() == 2);
    REQUIRE(different_channels->streams[0]["name"] == "vp0");
    REQUIRE(different_channels->streams[0]["channel"] == "camera0");
    REQUIRE(different_channels->streams[1]["name"] == "vp1");
    REQUIRE(different_channels->streams[1]["channel"] == "camera1");
    REQUIRE(different_channels->node_streams.size() == 2);
    REQUIRE(different_channels->node_streams[0].size() == 1);
    REQUIRE(different_channels->node_streams[0][0]["name"] == "vp0");
    REQUIRE(different_channels->node_streams[0][0]["channel"] == "camera0");
    REQUIRE(different_channels->node_streams[1].size() == 1);
    REQUIRE(different_channels->node_streams[1][0]["name"] == "vp1");
    REQUIRE(different_channels->node_streams[1][0]["channel"] == "camera1");
}

TEST_CASE("UnrealCluster C API starts one node") {
    MockSchemaServer http;
    REQUIRE(http.Started());
    MockTickServer tick;
    REQUIRE(tick.Started());

    UnrealCluster* cluster = unreal_cluster_create();
    REQUIRE(cluster != nullptr);

    std::atomic<bool> stop_sender{false};
    std::thread sender([&] {
        SendRepeatedly({
            MakeNode("cluster-start-test-node", "127.0.0.1", http.Port()),
        }, stop_sender);
    });
    REQUIRE(unreal_cluster_initialize(cluster) == 1);
    stop_sender.store(true);
    sender.join();

    UnrealClusterLaunchOptions options{};
    options.node_count = 1;
    auto& row = options.nodes[0];
    SetString(row.host, "127.0.0.1");
    SetString(row.engine_exe, "UE.exe");
    SetString(row.project_path, "D:/Projects/MyGame.uproject");
    SetString(row.scene, "Main");
    SetString(row.channel, "camera0");

    REQUIRE(unreal_cluster_start(cluster, &options) == 1);
    REQUIRE(unreal_cluster_last_error(cluster)[0] == '\0');

    const auto requests = http.LaunchRequests();
    REQUIRE(requests.size() == 1);
    REQUIRE(requests[0]["engine_exe"] == "UE.exe");
    REQUIRE(requests[0]["project"] == "D:/Projects/MyGame.uproject");
    REQUIRE(requests[0]["map"] == "/Game/Maps/Main");
    REQUIRE(requests[0]["node_name"] == "node0");
    REQUIRE(requests[0]["ndisplay"]["nDisplay"]["cluster"]["nodes"].size() == 1);
    REQUIRE(requests[0]["ndisplay"]["nDisplay"]["cluster"]["nodes"].contains("node0"));
    REQUIRE(requests[0]["streams"].size() == 1);
    REQUIRE(requests[0]["streams"][0]["channel"] == "camera0");

    REQUIRE(tick.WaitForLines(1));
    const auto lines = tick.Lines();
    REQUIRE(!lines.empty());
    const auto request_json = nlohmann::json::parse(lines[0]);
    REQUIRE(request_json.contains("t"));
    REQUIRE(request_json["scene"] == 0);
    REQUIRE(request_json["schemaHash"] == 1234);
    REQUIRE(request_json["cameras"].size() == 1);
    REQUIRE(request_json["cameras"][0]["cameraHandle"] == 1);
    REQUIRE(request_json["cameras"][0]["sensorX"] == 1920.0f);
    REQUIRE(request_json["cameras"][0]["sensorY"] == 1080.0f);

    // Starting again while running is rejected.
    REQUIRE(unreal_cluster_start(cluster, &options) == 0);
    REQUIRE(std::string(unreal_cluster_last_error(cluster)).find("already running")
            != std::string::npos);

    unreal_cluster_destroy(cluster);
}

TEST_CASE("UnrealCluster C API live discovery and null safety") {
    UnrealCluster* cluster = unreal_cluster_create();
    REQUIRE(cluster != nullptr);
    REQUIRE(unreal_cluster_initialize(cluster) == 1);

    std::atomic<bool> stop_sender{false};
    std::thread sender([&] {
        SendRepeatedly({
            MakeNode("cluster-test-live-node", "10.0.0.9", 9609),
        }, stop_sender);
    });

    bool found = false;
    const auto deadline = std::chrono::steady_clock::now() + 1500ms;
    while (std::chrono::steady_clock::now() < deadline) {
        UnrealNode nodes[16]{};
        uint32_t count = 0;
        if (unreal_cluster_get_nodes(cluster, nodes, 16, &count) == 1 &&
            FindNode(nodes, count, "cluster-test-live-node")) {
            found = true;
            break;
        }
        std::this_thread::sleep_for(20ms);
    }

    stop_sender.store(true);
    sender.join();
    REQUIRE(found);

    unreal_cluster_destroy(cluster);
    unreal_cluster_destroy(nullptr);

    UnrealNode nodes[1]{};
    uint32_t count = 0;
    REQUIRE(unreal_cluster_initialize(nullptr) == 0);
    REQUIRE(unreal_cluster_get_nodes(nullptr, nodes, 1, &count) == 0);
    REQUIRE(unreal_cluster_last_error(nullptr) != nullptr);
}
