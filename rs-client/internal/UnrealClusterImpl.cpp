#include "UnrealClusterImpl.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <set>
#include <memory>
#include <unordered_map>
#include <string>
#include <thread>
#include <utility>

#include "NdisplayBuilder.h"
#include "cluster_driver.h"
#include "finder.h"
#include "http.h"

namespace {

constexpr auto kDiscoveryTimeout = std::chrono::milliseconds(500);
constexpr uint16_t kDefaultDiscoveryPort = rs::kDiscoveryPort;
constexpr auto kDefaultNodeTtl = rs::kAnnouncementInterval * 10;

struct RunningNode {
    UnrealClusterImpl::LaunchNode config;
    uint16_t                      http_port = 0;
    int                           pid = 0;
    uint32_t                      scene_index = 0;
    uint64_t                      schema_hash = 0;
};

struct NodeFrameContext {
    uint32_t   scene_index = 0;
    uint64_t   schema_hash = 0;
    CameraData camera{};
};

// RenderStream-UE drops camera transforms if the request carries no camera
// entry (rs_getFrameCamera then returns a zeroed CameraData, producing an
// invalid aspect/FOV and a black viewport). Keep a valid default pose per
// known channel, matching the camera rig tracks used by the examples.
CameraData MakeDefaultCamera(std::string_view channel) {
    struct Pose {
        float x, y, z;
        float rx, ry, rz;
    };
    static constexpr Pose kPoses[] = {
        {-2.94f, 1.50f, -7.69f, 0.0f, 0.0f, 0.0f},
        {5.71f, 1.36f, 6.50f, 0.0f, 179.71f, 0.0f},
        {-11.395f, 8.30f, 7.40f, -20.0f, 84.1f, 0.0f},
        {12.40f, 7.70f, -8.60f, -30.0f, -90.0f, 0.0f},
    };

    size_t index = 0;
    constexpr std::string_view kPrefix = "camera";
    if (channel.rfind(kPrefix, 0) == 0 && channel.size() > kPrefix.size()) {
        const std::string_view suffix = channel.substr(kPrefix.size());
        if (!suffix.empty() &&
            std::all_of(suffix.begin(), suffix.end(),
                        [](unsigned char c) { return std::isdigit(c) != 0; })) {
            index = static_cast<size_t>(std::stoi(std::string(suffix))) %
                    (sizeof(kPoses) / sizeof(kPoses[0]));
        }
    }
    const Pose& pose = kPoses[index];

    CameraData camera{};
    camera.id = 1;
    camera.cameraHandle = 1;
    camera.x = pose.x;
    camera.y = pose.y;
    camera.z = pose.z;
    camera.rx = pose.rx;
    camera.ry = pose.ry;
    camera.rz = pose.rz;
    camera.sensorX = 1920.0f;
    camera.sensorY = 1080.0f;
    camera.focalLength = 960.0f;  // 90 degree horizontal FOV at 1920 sensor width
    camera.nearZ = 1.0f;
    camera.farZ = 10000.0f;
    camera.orthoWidth = -1.0f;
    return camera;
}

} // namespace

UnrealClusterImpl::UnrealClusterImpl() = default;

UnrealClusterImpl::~UnrealClusterImpl() {
    Destroy();
}

UnrealClusterImpl::Error UnrealClusterImpl::MakeError(std::errc code, std::string message) {
    return Error{std::make_error_code(code), std::move(message)};
}

std::expected<void, UnrealClusterImpl::Error> UnrealClusterImpl::Initialize() {
    std::lock_guard<std::mutex> lock(mutex_);

    if (state_ != State::Created) {
        return std::unexpected(MakeError(
            std::errc::operation_not_permitted,
            state_ == State::Destroyed
                ? "UnrealCluster has been destroyed"
                : "UnrealCluster is already initialized"));
    }

    rs::Finder::Options options;
    options.discovery_port = kDefaultDiscoveryPort;
    options.node_ttl = kDefaultNodeTtl;

    auto finder = std::make_unique<rs::Finder>(options);
    auto started = finder->Start();
    if (!started) {
        auto message = started.error().message();
        if (message.empty())
            message = "failed to start node discovery";
        return std::unexpected(Error{started.error(), std::move(message)});
    }

    std::this_thread::sleep_for(kDiscoveryTimeout);

    finder_ = std::move(finder);
    state_ = State::Initialized;
    return {};
}

std::expected<std::vector<UnrealClusterImpl::UnrealNode>, UnrealClusterImpl::Error>
UnrealClusterImpl::GetNodes() const {
    std::lock_guard<std::mutex> lock(mutex_);

    if (!IsActive(state_) || !finder_) {
        return std::unexpected(MakeError(
            std::errc::operation_not_permitted,
            state_ == State::Destroyed
                ? "UnrealCluster has been destroyed"
                : "UnrealCluster is not initialized"));
    }

    auto announcements = finder_->Nodes();
    std::vector<UnrealNode> nodes;
    nodes.reserve(announcements.size());
    for (auto& announcement : announcements) {
        UnrealNode node;
        node.name = std::move(announcement.name);
        node.host = std::move(announcement.ip);
        nodes.push_back(std::move(node));
    }
    return nodes;
}

std::expected<rs::schema, UnrealClusterImpl::Error>
UnrealClusterImpl::GetSchema(std::string_view host,
                             std::string_view project_path) const {
    uint16_t http_port = 0;
    std::string node_host;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!IsActive(state_) || !finder_) {
            return std::unexpected(MakeError(
                std::errc::operation_not_permitted,
                state_ == State::Destroyed
                    ? "UnrealCluster has been destroyed"
                    : "UnrealCluster is not initialized"));
        }

        const auto announcements = finder_->Nodes();
        const auto it = std::find_if(
            announcements.begin(), announcements.end(),
            [&](const rs::Announcement& announcement) {
                return announcement.ip == host;
            });
        if (it == announcements.end()) {
            return std::unexpected(MakeError(
                std::errc::host_unreachable,
                "node not found: " + std::string(host)));
        }
        node_host = it->ip;
        http_port = it->port;
    }

    auto schema = rs::http::GetRenderStreamSchema(node_host, http_port, project_path);
    if (!schema) {
        std::string message = schema.error().message;
        if (message.empty())
            message = "failed to get schema";
        return std::unexpected(Error{
            std::make_error_code(std::errc::io_error), std::move(message)});
    }
    return std::move(*schema);
}

std::expected<void, UnrealClusterImpl::Error>
UnrealClusterImpl::Start(const LaunchOptions& options) {
    if (options.nodes.empty() || options.nodes.size() > 2) {
        return std::unexpected(MakeError(
            std::errc::invalid_argument, "launch node count must be 1 or 2"));
    }

    std::set<std::string> seen_hosts;
    for (size_t i = 0; i < options.nodes.size(); ++i) {
        const auto& node = options.nodes[i];
        if (node.host.empty() || node.engine_exe.empty() ||
            node.project_path.empty() || node.scene.empty() ||
            node.channel.empty()) {
            return std::unexpected(MakeError(
                std::errc::invalid_argument,
                "launch node[" + std::to_string(i) + "] has empty required field"));
        }
        if (!seen_hosts.insert(node.host).second) {
            return std::unexpected(MakeError(
                std::errc::invalid_argument,
                "duplicate launch host: " + node.host));
        }
    }

    std::vector<std::pair<std::string, uint16_t>> endpoints;
    endpoints.reserve(options.nodes.size());
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ == State::Running) {
            return std::unexpected(MakeError(
                std::errc::operation_not_permitted,
                "UnrealCluster is already running"));
        }
        if (state_ != State::Initialized || !finder_) {
            return std::unexpected(MakeError(
                std::errc::operation_not_permitted,
                state_ == State::Destroyed
                    ? "UnrealCluster has been destroyed"
                    : "UnrealCluster is not initialized"));
        }

        const auto announcements = finder_->Nodes();
        for (size_t i = 0; i < options.nodes.size(); ++i) {
            const auto& desired_host = options.nodes[i].host;
            const auto it = std::find_if(
                announcements.begin(), announcements.end(),
                [&](const rs::Announcement& announcement) {
                    return announcement.ip == desired_host;
                });
            if (it == announcements.end()) {
                return std::unexpected(MakeError(
                    std::errc::host_unreachable,
                    "launch node[" + std::to_string(i) + "] not found: " +
                        desired_host));
            }
            endpoints.emplace_back(it->ip, it->port);
        }
    }

    std::vector<RunningNode> running(options.nodes.size());
    for (size_t i = 0; i < options.nodes.size(); ++i) {
        const auto& node = options.nodes[i];
        const auto& endpoint = endpoints[i];
        running[i].config = node;
        running[i].http_port = endpoint.second;

        auto schema = rs::http::GetRenderStreamSchema(
            endpoint.first, endpoint.second, node.project_path);
        if (!schema) {
            std::string message = schema.error().message;
            if (message.empty())
                message = "failed to get schema";
            return std::unexpected(MakeError(
                std::errc::io_error,
                "launch node[" + std::to_string(i) + "] (" + node.host +
                    "): " + message));
        }

        const auto scene_it = std::find_if(
            schema->scenes.begin(), schema->scenes.end(),
            [&](const rs::scene& scene) { return scene.name == node.scene; });
        if (scene_it == schema->scenes.end()) {
            return std::unexpected(MakeError(
                std::errc::invalid_argument,
                "launch node[" + std::to_string(i) + "] (" + node.host +
                    "): scene '" + node.scene + "' not found in schema"));
        }
        running[i].scene_index = static_cast<uint32_t>(
            std::distance(schema->scenes.begin(), scene_it));
        running[i].schema_hash = scene_it->hash;

        const bool channel_found = std::any_of(
            schema->channels.begin(), schema->channels.end(),
            [&](const std::string& channel) { return channel == node.channel; });
        if (!channel_found) {
            return std::unexpected(MakeError(
                std::errc::invalid_argument,
                "launch node[" + std::to_string(i) + "] (" + node.host +
                    "): channel '" + node.channel + "' not found in schema"));
        }
    }

    std::vector<NdisplayTarget> targets;
    targets.reserve(options.nodes.size());
    for (size_t i = 0; i < options.nodes.size(); ++i) {
        targets.push_back(NdisplayTarget{
            "node" + std::to_string(i),
            options.nodes[i].host,
            options.nodes[i].channel,
        });
    }

    auto plan = BuildNdisplayPlan(targets);
    if (!plan) {
        return std::unexpected(MakeError(
            std::errc::invalid_argument, plan.error()));
    }

    auto cleanup_launched = [&](size_t launched_count) {
        for (size_t i = 0; i < launched_count; ++i) {
            if (running[i].pid > 0) {
                (void)rs::http::KillUnreal(
                    endpoints[i].first, endpoints[i].second, running[i].pid);
            }
        }
    };

    size_t launched_count = 0;
    for (size_t i = 0; i < options.nodes.size(); ++i) {
        rs::http::LaunchRequest request;
        request.engine_exe = options.nodes[i].engine_exe;
        request.project = options.nodes[i].project_path;
        request.map = "/Game/Maps/" + options.nodes[i].scene;
        request.node_name = targets[i].logical_name;
        request.ndisplay = plan->ndisplay;
        request.streams = i < plan->node_streams.size()
            ? plan->node_streams[i]
            : plan->streams;

        auto launched = rs::http::LaunchRenderStream(
            endpoints[i].first, endpoints[i].second, request);
        if (!launched) {
            std::string message = launched.error().message;
            if (message.empty())
                message = "failed to launch";
            cleanup_launched(launched_count);
            return std::unexpected(MakeError(
                std::errc::io_error,
                "launch node[" + std::to_string(i) + "] (" + options.nodes[i].host +
                    "): " + message));
        }

        running[i].pid = launched->pid;
        ++launched_count;
    }

    auto frame_contexts =
        std::make_shared<std::unordered_map<std::string, NodeFrameContext>>();
    std::vector<rs::ClusterDriver::Node> driver_nodes;
    driver_nodes.reserve(options.nodes.size());
    for (size_t i = 0; i < options.nodes.size(); ++i) {
        const std::string node_id = "node" + std::to_string(i);
        rs::ClusterDriver::Node node;
        node.id = node_id;
        node.host = running[i].config.host;
        node.tick_port = rs::kTickPort;
        node.connect_retries = 30;
        driver_nodes.push_back(std::move(node));

        NodeFrameContext context;
        context.scene_index = running[i].scene_index;
        context.schema_hash = running[i].schema_hash;
        context.camera = MakeDefaultCamera(options.nodes[i].channel);
        frame_contexts->emplace(node_id, context);
    }

    rs::ClusterDriver::Options driver_options;
    driver_options.tick.fps = 60.0;

    auto driver = std::make_unique<rs::ClusterDriver>(
        std::move(driver_nodes), driver_options);
    driver->SetFrameBuilder(
        [frame_contexts](const rs::TickFrame&, std::string_view node_id,
                         rs::Request& req) {
            const auto it = frame_contexts->find(std::string(node_id));
            if (it == frame_contexts->end())
                return;
            const NodeFrameContext& context = it->second;
            req.scene = context.scene_index;
            req.schema_hash = context.schema_hash;
            req.cameras = {context.camera};
        });

    auto started = driver->Start();
    if (!started) {
        std::string message = started.error().message;
        if (message.empty())
            message = "failed to start cluster tick";
        cleanup_launched(launched_count);
        return std::unexpected(MakeError(std::errc::io_error, message));
    }

    bool destroyed_while_starting = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ != State::Initialized || !finder_) {
            destroyed_while_starting = true;
        } else {
            driver_ = std::move(driver);
            state_ = State::Running;
        }
    }

    if (destroyed_while_starting) {
        driver.reset();
        cleanup_launched(launched_count);
        return std::unexpected(MakeError(
            std::errc::operation_not_permitted,
            "UnrealCluster was destroyed while starting"));
    }

    return {};
}

void UnrealClusterImpl::Destroy() noexcept {
    std::unique_ptr<rs::ClusterDriver> driver;
    std::unique_ptr<rs::Finder> finder;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ == State::Destroyed)
            return;
        driver = std::move(driver_);
        finder = std::move(finder_);
        state_ = State::Destroyed;
    }

    driver.reset();
    if (finder)
        finder->Stop();
}
