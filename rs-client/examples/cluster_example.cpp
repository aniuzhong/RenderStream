// cluster_example.cpp - Dual-node nDisplay cluster launcher.
//
// 1. Discovers rs-agent nodes on LAN
// 2. Generates a shared nDisplay config with all discovered nodes
// 3. Launches UE on each node with the same config
// 4. Connects a RenderStreamClient to each node's DLL TCP port
// 5. Runs tick loops in parallel threads for 60 seconds
// 6. Gracefully stops clients and kills remote UE processes
//
// Usage: cluster_example.exe [timeout_ms]

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>
#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>

#include "camera_rig.h"
#include "IRenderStreamClient.h"
#include "ndisplay.hpp"

static constexpr int    kTickPort  = 9581;
static constexpr double kFps       = 60.0;
static constexpr int    kRunSecs   = 120;

struct NodeConfig {
    const char* name;
    const char* engine_exe;
    const char* project_path;
};

static const NodeConfig kNodes[] = {
    {"node0",
     "D:/Epic Games/UE_5.9/Engine/Binaries/Win64/UnrealEditor.exe",
     "D:/Unreal Projects/nDisplay_Demo_59/nDisplay_Demo.uproject"},
    {"node1",
     "C:/Users/hido/Epic Games/UE_5.9/Engine/Binaries/Win64/UnrealEditor.exe",
     "D:/Unreal Projects/nDisplay_Demo_59/nDisplay_Demo.uproject"},
};

// ── Discovered node ────────────────────────────────────────────────────

struct DiscoveredNode {
    std::string name;
    std::string ip;
    int         port = 9580;
};

// ── Per-node callback context ──────────────────────────────────────────

struct ClientLogCtx {
    std::shared_ptr<spdlog::logger> frame_log;
    std::shared_ptr<spdlog::logger> ue_log;
    std::shared_ptr<spdlog::logger> prof_out;
    std::shared_ptr<spdlog::logger> stat_out;
    int prof_counter = 0;
};

static void OnFrameAck(const CameraResponseData* ack, void* userdata) {
    auto* ctx = static_cast<ClientLogCtx*>(userdata);
    ctx->frame_log->info("t={:.3f} camera(id={} x={:.2f} y={:.2f} z={:.2f})",
        ack->tTracked, ack->camera.id, ack->camera.x, ack->camera.y, ack->camera.z);
}

static void OnStatus(const char* text, void* userdata) {
    auto* ctx = static_cast<ClientLogCtx*>(userdata);
    ctx->stat_out->info("{}", text);
}

static void OnLog(const char* text, void* userdata) {
    auto* ctx = static_cast<ClientLogCtx*>(userdata);
    ctx->ue_log->info("{}", text);
}

static void OnProfiling(const char* json, void* userdata) {
    auto* ctx = static_cast<ClientLogCtx*>(userdata);
    ctx->prof_counter = (ctx->prof_counter + 1) % 120;
    if (ctx->prof_counter != 1) return;
    auto j = nlohmann::json::parse(json);
    float ft = 0, gt = 0, at = 0;
    for (const auto& e : j["entries"]) {
        std::string n = e.value("name", "");
        if (n == "Frame Time")      ft = e.value("value", 0.0f);
        else if (n == "GPU Time")   gt = e.value("value", 0.0f);
        else if (n == "Await Time") at = e.value("value", 0.0f);
    }
    float fps = ft > 0.0f ? 1000.0f / ft : 0.0f;
    ctx->prof_out->info("frame={:.1f}ms ({:.0f}fps) gpu={:.1f}ms await={:.1f}ms", ft, fps, gt, at);
}

// ── Discovery callback ─────────────────────────────────────────────────

static int OnNodeDiscovered(const char* name, const char* ip, int port, void* userdata) {
    auto* vec = static_cast<std::vector<DiscoveredNode>*>(userdata);
    vec->push_back({name, ip, port});
    return 0;  // collect all
}

// ── Camera rigs ────────────────────────────────────────────────────────

static std::vector<CameraRig> BuildCameraRigs() {
    struct Track { double t, x, y, z, rx, ry, rz, fov; };
    static const Track kTracks[][3] = {
        {{0.0, -2.94, 1.50, -7.69,  0.0,   0.0, 0.0, 90.0},
         {3.0,  2.00, 1.50, -7.69,  0.0,   0.0, 0.0, 90.0},
         {6.0, -2.94, 1.50, -7.69,  0.0,   0.0, 0.0, 90.0}},
        {{0.0,  5.71, 1.36,  6.50,  0.0, 179.71, 0.0, 90.0},
         {3.0, -5.59, 1.36,  6.50,  0.0, 179.71, 0.0, 90.0},
         {6.0,  5.71, 1.36,  6.50,  0.0, 179.71, 0.0, 90.0}},
        {{0.0, -11.395, 8.30,  7.40, -20.0, 84.1, 0.0, 90.0},
         {3.0, -11.395, 8.30, -5.00, -20.0, 84.1, 0.0, 90.0},
         {6.0, -11.395, 8.30,  7.40, -20.0, 84.1, 0.0, 90.0}},
        {{0.0, 12.40, 7.70, -8.60, -30.0, -90.0, 0.0, 90.0},
         {3.0, 12.40, 7.70,  7.00, -30.0, -90.0, 0.0, 90.0},
         {6.0, 12.40, 7.70, -8.60, -30.0, -90.0, 0.0, 90.0}},
    };

    std::vector<CameraRig> rigs(4);
    for (int i = 0; i < 4; ++i) {
        rigs[i].SetLoop(true);
        rigs[i].SetSensorSize(1920, 1080);
        for (const auto& k : kTracks[i])
            rigs[i].AddSample(k.t, k.x, k.y, k.z, k.rx, k.ry, k.rz, k.fov);
    }
    return rigs;
}

// ── Log setup ──────────────────────────────────────────────────────────

static std::string LogDir() {
    std::filesystem::path p;
#ifdef _WIN32
    const wchar_t* appdata = nullptr;
    _wdupenv_s((wchar_t**)&appdata, nullptr, L"LOCALAPPDATA");
    p = appdata ? appdata : L".";
    free((void*)appdata);
#else
    const char* home = std::getenv("HOME");
    p = home ? home : ".";
    p /= ".local/share";
#endif
    p /= "RenderStream/rs-client";
    std::filesystem::create_directories(p);
    return p.string();
}

static ClientLogCtx* MakeClientLogContext(const char* tag) {
    auto dir = LogDir();
    auto* ctx = new ClientLogCtx();

    ctx->frame_log = spdlog::basic_logger_mt(
        fmt::format("{}_frame", tag),
        fmt::format("{}/{}.frame.log", dir, tag));
    ctx->frame_log->set_pattern("[%Y-%m-%d %H:%M:%S.%e] %v");

    ctx->ue_log = spdlog::basic_logger_mt(
        fmt::format("{}_ue", tag),
        fmt::format("{}/{}.ue.log", dir, tag));
    ctx->ue_log->set_pattern("[%Y-%m-%d %H:%M:%S.%e] %v");

    ctx->prof_out = spdlog::stdout_color_mt(fmt::format("{}_prof", tag));
    ctx->prof_out->set_pattern(fmt::format("[%n] %v"));

    ctx->stat_out = spdlog::stdout_color_mt(fmt::format("{}_stat", tag));
    ctx->stat_out->set_pattern(fmt::format("[%n] %v"));

    return ctx;
}

// ── nDisplay config ────────────────────────────────────────────────────

static nlohmann::json GenerateNdisplayConfig(const DiscoveredNode* nodes, int count) {
    ndisplay::Configuration cfg;
    cfg.description = "cluster example";
    cfg.override_viewports_from_external_config = true;

    for (int i = 0; i < count; ++i) {
        ndisplay::Node node;
        node.name = kNodes[i].name;
        node.host = nodes[i].ip;
        node.window = {0, 0, 1920, 1080};

        ndisplay::Viewport v;
        v.name    = "vp0";
        v.region  = {0, 0, 1920, 1080};
        v.allow_cross_gpu_transfer = true;
        v.projection.type        = ndisplay::ProjectionType::kCustom;
        v.projection.custom_type = "renderstream";
        node.viewports.push_back(v);

        node.postprocess["rs"] = {"renderstream_capture", {}};
        cfg.nodes.push_back(node);
    }

    cfg.primary_node.id = kNodes[0].name;
    cfg.primary_node.port_cluster_sync        = 27010;
    cfg.primary_node.port_cluster_events_json  = 27012;
    cfg.primary_node.port_cluster_events_binary = 27013;

    cfg.network.connect_retries_amount      = "300";
    cfg.network.connect_retry_delay         = "1000";
    cfg.network.game_start_barrier_timeout  = "120000";
    cfg.network.frame_start_barrier_timeout = "120000";
    cfg.network.frame_end_barrier_timeout   = "120000";
    cfg.network.render_sync_barrier_timeout = "120000";
    cfg.render_sync_policy = "None";
    cfg.input_sync_policy  = "None";

    // Secondary-node failures are dropped without promoting anyone: enable failover
    // but do not declare critical nodes or primary backups.
    cfg.failover.enabled = true;

    for (const auto& error : ndisplay::Validate(cfg)) {
        fprintf(stderr, "nDisplay config error: %s\n", error.c_str());
    }

    nlohmann::json result;
    ndisplay::to_json(result, cfg);
    return result;
}

// ── Streams JSON ───────────────────────────────────────────────────────

static nlohmann::json BuildStreams() {
    return nlohmann::json::array({
        {{"name", "vp0"}, {"channel", "camera0"}, {"width", 1920}, {"height", 1080}, {"viewpoint", 0}}
    });
}

// ── Main ───────────────────────────────────────────────────────────────

int main(int argc, char* argv[]) {
    int timeout_ms = (argc > 1) ? atoi(argv[1]) : 500;

    fprintf(stderr, "=== Cluster Example ===\n");
    fprintf(stderr, "  tick: %d  fps: %.0f  run: %ds  timeout: %dms\n",
            kTickPort, kFps, kRunSecs, timeout_ms);

    auto* client = CreateRenderStreamClient();

    // 1. Discover
    fprintf(stderr, "Discovering nodes...\n");
    std::vector<DiscoveredNode> all_nodes;
    int total = client->Discover(timeout_ms, OnNodeDiscovered, &all_nodes);
    fprintf(stderr, "Found %d node(s)\n\n", total);
    if (total == 0) {
        fprintf(stderr, "No nodes found.\n");
        DestroyRenderStreamClient(client);
        return 1;
    }

    DiscoveredNode nodes[2];
    int assigned = 0;
    for (const auto& n : all_nodes) {
        if (n.ip == "10.241.12.217")      { nodes[0] = n; ++assigned; }
        else if (n.ip == "10.241.12.246") { nodes[1] = n; ++assigned; }
    }
    if (assigned < 2) {
        fprintf(stderr, "ERROR: need both .217 and .246, got %d\n", assigned);
        DestroyRenderStreamClient(client);
        return 1;
    }
    fprintf(stderr, "  node0 (primary)   -> %s (%s)\n", nodes[0].name.c_str(), nodes[0].ip.c_str());
    fprintf(stderr, "  node1 (secondary) -> %s (%s)\n\n", nodes[1].name.c_str(), nodes[1].ip.c_str());

    // 2. Schema
    fprintf(stderr, "Querying schema from %s...\n", nodes[0].name.c_str());
    auto* schema_cli = CreateRenderStreamClient();
    nlohmann::json scenes;
    bool schema_ok = false;
    struct Ctx { nlohmann::json* sc; bool* ok; };
    Ctx ctx{&scenes, &schema_ok};
    schema_cli->LoadSchema(nodes[0].ip.c_str(), nodes[0].port, kNodes[0].project_path,
        [](const char* json, void* p) {
            auto* c = static_cast<Ctx*>(p);
            auto schema = nlohmann::json::parse(json);
            *c->sc = schema.value("scenes", nlohmann::json::array());
            *c->ok = true;
        }, &ctx);
    if (!schema_ok) {
        fprintf(stderr, "  schema not found\n");
        DestroyRenderStreamClient(schema_cli);
        DestroyRenderStreamClient(client);
        return 1;
    }
    uint64_t scene_hash = schema_cli->SchemaHash();
    fprintf(stderr, "  schema hash=%llu\n\n",
        static_cast<unsigned long long>(scene_hash));
    DestroyRenderStreamClient(schema_cli);

    // 3. Build camera rigs
    auto rigs = BuildCameraRigs();

    // 4. Build config + streams
    auto ndisplay_json = GenerateNdisplayConfig(nodes, 2);
    auto streams_json  = BuildStreams();
    fprintf(stderr, "Viewport layout: 1x 1920x1080 camera0 per node\n");
    fprintf(stderr, "nDisplay config: %zu bytes\n\n", ndisplay_json.dump().size());

    // 5. Launch UE on each node
    std::vector<int> pids;
    for (int i = 0; i < 2; ++i) {
        const auto& cfg = kNodes[i];

        std::string scene_name = "Main";
        if (!scenes.empty())
            scene_name = scenes[0].value("name", "Main");

        nlohmann::json launch_body;
        launch_body["engine_exe"] = cfg.engine_exe;
        launch_body["project"]    = cfg.project_path;
        launch_body["map"]        = "/Game/Maps/" + scene_name;
        launch_body["node_name"]  = cfg.name;
        launch_body["ndisplay"]   = ndisplay_json;
        launch_body["streams"]    = streams_json;

        fprintf(stderr, "Launching %s (%s)...\n", cfg.name, nodes[i].ip.c_str());
        auto* launch_cli = CreateRenderStreamClient();
        int pid = launch_cli->LaunchUnrealEditor(nodes[i].ip.c_str(), nodes[i].port, launch_body.dump().c_str());
        DestroyRenderStreamClient(launch_cli);
        if (pid == 0) {
            fprintf(stderr, "  FAILED\n");
        } else {
            fprintf(stderr, "  ok (pid=%d)\n", pid);
        }
        pids.push_back(pid);
    }
    fprintf(stderr, "\n");

    // 6. Create clients
    fprintf(stderr, "Logs -> %s\n\n", LogDir().c_str());

    std::vector<IRenderStreamClient*> clients;
    std::vector<ClientLogCtx*> log_ctxs;
    std::vector<std::thread> threads;

    for (int i = 0; i < 2; ++i) {
        if (pids[i] == 0) continue;
        auto* c = CreateRenderStreamClient();
        c->SetCameras(nullptr, static_cast<uint32_t>(rigs.size()));
        c->SetSchemaHash(scene_hash);
        c->SetFps(kFps);
        auto* ctx = MakeClientLogContext(kNodes[i].name);
        log_ctxs.push_back(ctx);

        c->SetFrameAckCallback(OnFrameAck, ctx);
        c->SetStatusCallback(OnStatus, ctx);
        c->SetLogCallback(OnLog, ctx);
        c->SetProfilingCallback(OnProfiling, ctx);
        c->SetBuildCamerasCallback([](double t, CameraData* cams, uint32_t n, void* ctx) {
            auto* rigs = static_cast<std::vector<CameraRig>*>(ctx);
            for (uint32_t i = 0; i < n && i < rigs->size(); ++i)
                cams[i] = (*rigs)[i].Evaluate(t);
        }, &rigs);

        fprintf(stderr, "[%s] connecting to %s:%d...\n",
                kNodes[i].name, nodes[i].ip.c_str(), kTickPort);
        if (!c->Connect(nodes[i].ip.c_str(), 60, kTickPort)) {
            fprintf(stderr, "[%s] WARNING: could not connect\n", kNodes[i].name);
            DestroyRenderStreamClient(c);
            continue;
        }
        clients.push_back(c);
    }

    if (clients.empty()) {
        fprintf(stderr, "No clients connected.\n");
        DestroyRenderStreamClient(client);
        return 1;
    }

    // 7. Start tick loops
    fprintf(stderr, "\nStarting %zu client(s) for %d seconds...\n\n",
            clients.size(), kRunSecs);
    for (auto* c : clients)
        threads.emplace_back([c] { c->Start(); });

    // 8. Wait, then graceful shutdown
    std::this_thread::sleep_for(std::chrono::seconds(kRunSecs));
    fprintf(stderr, "\n--- %ds elapsed, stopping clients ---\n", kRunSecs);

    for (auto* c : clients)
        c->Stop();

    for (auto& t : threads)
        t.join();

    fprintf(stderr, "All clients stopped.\n\n");

    // 9. Kill remote UEs
    fprintf(stderr, "Killing remote UE processes...\n");
    for (int i = 0; i < 2; ++i) {
        if (pids[i] != 0) {
            auto* kill_cli = CreateRenderStreamClient();
            int ok = kill_cli->KillUnrealEditor(nodes[i].ip.c_str(), nodes[i].port, pids[i]);
            fprintf(stderr, "  kill %s:%d (pid=%d) -> %s\n",
                    nodes[i].ip.c_str(), nodes[i].port, pids[i], ok ? "ok" : "fail");
            DestroyRenderStreamClient(kill_cli);
        }
    }

    // Cleanup
    for (auto* c : clients)
        DestroyRenderStreamClient(c);
    for (auto* ctx : log_ctxs)
        delete ctx;
    DestroyRenderStreamClient(client);

    fprintf(stderr, "\nDone.\n");
    return 0;
}
