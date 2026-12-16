// single_4_viewports_example.cpp - single-node 4-viewport tick source.
//
// Launches a 4-viewport UE session, then connects to renderstream.dll's
// TCP listener and sends NDJSON ticks at 60 fps.  Uses the C-style
// IRenderStreamClient interface via the DLL factory.
//
// Usage:
//   single_4_viewports_example [timeout_ms] [options]
//
// Options:
//   --ue-version 5.8          Use D:/Epic Games/UE_5.8 + nDisplay_Demo_58
//   --engine <path>           Explicit UnrealEditor.exe path
//   --project <path>          Explicit .uproject path
//   --node <name>             nDisplay node name (default: node0)
//   --map <path>              Override /Game/Maps/<scene> from schema
//   --fps <n>                 Tick rate (default: 60)
//   --timeout <ms>            Discovery timeout (default: 500)
//   --dry-run                 Query node/schema, print launch body, don't launch
//   --help                    Show this help
//
// Environment variables (CLI options override them):
//   RS_UE_VERSION, RS_ENGINE_EXE, RS_PROJECT, RS_NODE_NAME,
//   RS_MAP, RS_FPS, RS_TIMEOUT_MS

#include <cctype>
#include <cstdio>
#include <cstdlib>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "camera_rig.h"
#include "IRenderStreamClient.h"
#include "ndisplay.hpp"

// Image-test helpers depend on the optional image-transport implementation
// (common/image_transport.h + client image API).  Keep the example buildable
// when that experimental transport code is stashed, and enable the helpers
// automatically once it is restored.
#if defined(__has_include)
#  if __has_include("image_transport.h")
#    define RS_HAS_IMAGE_TRANSPORT 1
#  endif
#endif
#ifndef RS_HAS_IMAGE_TRANSPORT
#  define RS_HAS_IMAGE_TRANSPORT 0
#endif

static constexpr int    kTickPort = 9581;
static constexpr double kDefaultFps = 60.0;
static constexpr int    kDefaultTimeoutMs = 500;

static const char* kDefaultEngineExe =
    "D:/Epic Games/UE_5.7/Engine/Binaries/Win64/UnrealEditor.exe";
static const char* kDefaultProjectPath =
    "D:/Unreal Projects/nDisplay_Demo_57/nDisplay_Demo.uproject";
static const char* kDefaultNodeName = "node0";

struct Options {
    int         timeout_ms = kDefaultTimeoutMs;
    double      fps        = kDefaultFps;
    std::string engine_exe = kDefaultEngineExe;
    std::string project_path = kDefaultProjectPath;
    std::string node_name  = kDefaultNodeName;
    std::string map_override;
    std::string channel_override;
    bool        dry_run    = false;
    bool        image_test = false;
    bool        image_animate = false;
    bool        no_cameras = false;
    bool        static_camera = false;
};

static const char* EnvOr(const char* name, const char* fallback) {
    const char* value = std::getenv(name);
    return (value && value[0]) ? value : fallback;
}

static bool StartsWith(const std::string& value, const char* prefix) {
    return value.rfind(prefix, 0) == 0;
}

// Convert "5.8", "UE_5.8", "58" or "8" into the win11 install layout.
static bool ApplyUeVersion(Options& opt, const std::string& raw, std::string& error) {
    std::string version = raw;
    if (StartsWith(version, "UE_"))
        version = version.substr(3);

    if (version.size() == 1 && std::isdigit(static_cast<unsigned char>(version[0])))
        version = "5." + version;
    else if (version.size() == 2 &&
             std::isdigit(static_cast<unsigned char>(version[0])) &&
             std::isdigit(static_cast<unsigned char>(version[1])))
        version = version.substr(0, 1) + "." + version.substr(1);

    // Strip patch component, e.g. 5.8.0 -> 5.8.
    const auto first_dot = version.find('.');
    if (first_dot == std::string::npos || first_dot + 1 >= version.size()) {
        error = "invalid UE version '" + raw + "' (expected e.g. 5.8)";
        return false;
    }
    const auto second_dot = version.find('.', first_dot + 1);
    if (second_dot != std::string::npos)
        version = version.substr(0, second_dot);

    if (!StartsWith(version, "5.")) {
        error = "only UE 5.x is supported, got '" + raw + "'";
        return false;
    }

    const std::string minor = version.substr(2);
    const std::string suffix = "5" + minor;  // 5.8 -> 58
    opt.engine_exe =
        "D:/Epic Games/UE_" + version + "/Engine/Binaries/Win64/UnrealEditor.exe";
    opt.project_path =
        "D:/Unreal Projects/nDisplay_Demo_" + suffix + "/nDisplay_Demo.uproject";
    return true;
}

static void PrintUsage() {
    fprintf(stderr,
        "Usage: single_4_viewports_example [timeout_ms] [options]\n"
        "  --ue-version <5.x>   Use D:/Epic Games/UE_5.x + nDisplay_Demo_5x\n"
        "  --engine <path>      Explicit UnrealEditor.exe path\n"
        "  --project <path>     Explicit .uproject path\n"
        "  --node <name>        nDisplay node name (default: node0)\n"
        "  --map <path>         Override /Game/Maps/<scene> from schema\n"
        "  --fps <n>            Tick rate (default: 60)\n"
        "  --timeout <ms>       Discovery timeout (default: 500)\n"
        "  --dry-run            Query schema, print launch body, don't launch\n"
        "  --help               Show this help\n"
        "\n"
        "Environment: RS_UE_VERSION, RS_ENGINE_EXE, RS_PROJECT,\n"
        "             RS_NODE_NAME, RS_MAP, RS_FPS, RS_TIMEOUT_MS\n");
}

static bool ParseOptions(int argc, char** argv, Options& opt, bool& show_help,
                         std::string& error) {
    // Environment defaults.
    if (const char* env = std::getenv("RS_UE_VERSION"); env && env[0]) {
        if (!ApplyUeVersion(opt, env, error))
            return false;
    }
    if (const char* env = std::getenv("RS_ENGINE_EXE"); env && env[0])
        opt.engine_exe = env;
    if (const char* env = std::getenv("RS_PROJECT"); env && env[0])
        opt.project_path = env;
    if (const char* env = std::getenv("RS_NODE_NAME"); env && env[0])
        opt.node_name = env;
    if (const char* env = std::getenv("RS_MAP"); env && env[0])
        opt.map_override = env;
    if (const char* env = std::getenv("RS_FPS"); env && env[0])
        opt.fps = std::atof(env);
    if (const char* env = std::getenv("RS_TIMEOUT_MS"); env && env[0])
        opt.timeout_ms = std::atoi(env);

    bool positional_seen = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto need_value = [&](const char* name) -> const char* {
            if (i + 1 >= argc) {
                error = std::string("missing value for ") + name;
                return nullptr;
            }
            return argv[++i];
        };

        if (arg == "--help" || arg == "-h") {
            show_help = true;
            return true;
        } else if (arg == "--ue-version") {
            const char* value = need_value("--ue-version");
            if (!value) return false;
            if (!ApplyUeVersion(opt, value, error)) return false;
        } else if (arg == "--engine") {
            const char* value = need_value("--engine");
            if (!value) return false;
            opt.engine_exe = value;
        } else if (arg == "--project") {
            const char* value = need_value("--project");
            if (!value) return false;
            opt.project_path = value;
        } else if (arg == "--node") {
            const char* value = need_value("--node");
            if (!value) return false;
            opt.node_name = value;
        } else if (arg == "--map") {
            const char* value = need_value("--map");
            if (!value) return false;
            opt.map_override = value;
        } else if (arg == "--fps") {
            const char* value = need_value("--fps");
            if (!value) return false;
            opt.fps = std::atof(value);
            if (opt.fps <= 0.0) {
                error = "--fps must be > 0";
                return false;
            }
        } else if (arg == "--timeout") {
            const char* value = need_value("--timeout");
            if (!value) return false;
            opt.timeout_ms = std::atoi(value);
            if (opt.timeout_ms < 0) {
                error = "--timeout must be >= 0";
                return false;
            }
        } else if (arg == "--dry-run") {
            opt.dry_run = true;
        } else if (arg == "--image-test") {
            opt.image_test = true;
        } else if (arg == "--image-animate") {
            opt.image_test = true;
            opt.image_animate = true;
        } else if (arg == "--no-cameras") {
            opt.no_cameras = true;
        } else if (arg == "--static-camera") {
            opt.static_camera = true;
        } else if (arg == "--channel") {
            const char* value = need_value("--channel");
            if (!value) return false;
            opt.channel_override = value;
        } else if (!arg.empty() && arg[0] == '-') {
            error = "unknown option '" + arg + "'";
            return false;
        } else if (!positional_seen) {
            // Backwards-compatible first positional: timeout in ms.
            opt.timeout_ms = std::atoi(arg.c_str());
            positional_seen = true;
        } else {
            error = "unexpected positional argument '" + arg + "'";
            return false;
        }
    }
    return true;
}

// -- Viewport layout (2x2 grid) ----------------------------------------

struct NodeInfoCtx { int* w; int* h; bool* ok; };

struct Viewport {
    std::string name;
    std::string channel;
    int x, y, w, h;
};

static std::vector<Viewport> BuildViewports(int screen_w, int screen_h) {
    int vp_w = screen_w / 2;
    int vp_h = screen_h / 2;
    fprintf(stderr, "  screen %dx%d -> 2x2 grid %dx%d per viewport\n",
            screen_w, screen_h, vp_w, vp_h);

    std::vector<Viewport> vps;
    vps.push_back({"layer0", "camera0", 0,      0,      vp_w, vp_h});
    vps.push_back({"layer1", "camera1", vp_w,   0,      vp_w, vp_h});
    vps.push_back({"layer2", "camera2", 0,      vp_h,  vp_w, vp_h});
    vps.push_back({"layer3", "camera3", vp_w,    vp_h,  vp_w, vp_h});
    return vps;
}

static int CameraIndex(const std::string& channel) {
    auto pos = channel.rfind("camera");
    if (pos == std::string::npos) return 0;
    return std::atoi(channel.c_str() + pos + 6);
}

// -- Camera rigs --------------------------------------------------------

static std::vector<CameraRig> BuildCameraRigs(const std::vector<Viewport>& vps) {
    struct Track { double t, x, y, z, rx, ry, rz, fov; };
    static const Track kTracks[][3] = {
        { {0, -2.94,   1.50, -7.69,   0.0,   0.0, 0, 90},
          {3,  2.00,   1.50, -7.69,   0.0,   0.0, 0, 90},
          {6, -2.94,   1.50, -7.69,   0.0,   0.0, 0, 90} },
        { {0,  5.71,   1.36,  6.50,   0.0, 179.71, 0, 90},
          {3, -5.59,   1.36,  6.50,   0.0, 179.71, 0, 90},
          {6,  5.71,   1.36,  6.50,   0.0, 179.71, 0, 90} },
        { {0, -11.395, 8.30,  7.40, -20.0,  84.1,  0, 90},
          {3, -11.395, 8.30, -5.00, -20.0,  84.1,  0, 90},
          {6, -11.395, 8.30,  7.40, -20.0,  84.1,  0, 90} },
        { {0, 12.40,   7.70, -8.60, -30.0, -90.0,  0, 90},
          {3, 12.40,   7.70,  7.00, -30.0, -90.0,  0, 90},
          {6, 12.40,   7.70, -8.60, -30.0, -90.0,  0, 90} },
    };

    std::vector<CameraRig> rigs;
    for (const auto& vp : vps) {
        CameraRig rig;
        rig.SetLoop(true);
        rig.SetSensorSize(vp.w, vp.h);
        const auto& t = kTracks[CameraIndex(vp.channel) % 4];
        for (const auto& k : t)
            rig.AddSample(k.t, k.x, k.y, k.z, k.rx, k.ry, k.rz, k.fov);
        rigs.push_back(rig);
    }
    return rigs;
}

// -- Callbacks ----------------------------------------------------------

#if RS_HAS_IMAGE_TRANSPORT
static IRenderStreamClient* g_anim_client = nullptr;
static int g_anim_phase = -1;

static void ApplyTestImagePhase(IRenderStreamClient* client, int phase) {
    if (!client) return;
    const uint32_t nimg = client->ImageParameterCount();
    const uint32_t w = phase == 1 ? 512u : (phase == 2 ? 320u : 256u);
    const uint32_t h = phase == 1 ? 320u : (phase == 2 ? 512u : 256u);
    std::vector<uint8_t> pixels(static_cast<size_t>(w) * h * 4);
    for (uint32_t i = 0; i < nimg; ++i) {
        for (uint32_t y = 0; y < h; ++y) {
            for (uint32_t x = 0; x < w; ++x) {
                uint8_t* p = &pixels[(static_cast<size_t>(y) * w + x) * 4];
                const bool right = x >= w / 2;
                const bool bottom = y >= h / 2;
                if (phase == 0) {
                    if (!right && !bottom) { p[0] = 255; p[1] = 0; p[2] = 0; }
                    else if (right && !bottom) { p[0] = 0; p[1] = 255; p[2] = 0; }
                    else if (!right && bottom) { p[0] = 0; p[1] = 0; p[2] = 255; }
                    else { p[0] = 255; p[1] = 255; p[2] = static_cast<uint8_t>((i * 23) & 0xff); }
                } else if (phase == 1) {
                    if (!right && !bottom) { p[0] = 0; p[1] = 255; p[2] = 255; }
                    else if (right && !bottom) { p[0] = 255; p[1] = 0; p[2] = 255; }
                    else if (!right && bottom) { p[0] = 255; p[1] = 255; p[2] = 255; }
                    else { p[0] = 255; p[1] = 128; p[2] = 0; }
                } else {
                    if (!right && !bottom) { p[0] = 255; p[1] = 0; p[2] = 255; }
                    else if (right && !bottom) { p[0] = 0; p[1] = 255; p[2] = 0; }
                    else if (!right && bottom) { p[0] = 255; p[1] = 255; p[2] = 0; }
                    else { p[0] = 0; p[1] = 0; p[2] = 0; }
                }
                p[3] = 255;
            }
        }
        client->SetImageByIndex(i, w, h, RS_FMT_RGBA8, pixels.data(), static_cast<uint32_t>(pixels.size()));
    }
}
#endif  // RS_HAS_IMAGE_TRANSPORT

static void OnBuildParams(double t, float* values, uint32_t count, void* ctx) {
    (void)ctx;
#if RS_HAS_IMAGE_TRANSPORT
    if (g_anim_client && g_anim_phase >= 0) {
        int phase = t < 10.0 ? 0 : (t < 20.0 ? 1 : 2);
        if (phase != g_anim_phase) {
            g_anim_phase = phase;
            fprintf(stderr, "  [image-test] switching to phase %d (size %s)\n",
                    phase, phase == 1 ? "512x320" : (phase == 2 ? "320x512" : "256x256"));
            ApplyTestImagePhase(g_anim_client, phase);
        }
    }
#endif
    if (count >= 5) {
        values[0] = 0.5f + 0.5f * (float)std::sin(t * 1.5);
        values[1] = 0.3f + 0.3f * (float)std::sin(t * 2.0 + 1.0);
        values[2] = 0.7f + 0.3f * (float)std::sin(t * 3.0 + 2.0);
        values[3] = 1.0f;
        values[4] = 10.0f + 10.0f * (float)std::sin(t * 2.0);
        static int frame = 0;
        if (++frame <= 10 || frame % 120 == 0)
            fprintf(stderr, "  [params] t=%.3f rgba=%.2f,%.2f,%.2f,%.2f intensity=%.1f\n",
                t, values[0], values[1], values[2], values[3], values[4]);
    }
}

static void OnBuildTexts(double t, char** texts, uint32_t count, void*) {
    if (count > 0 && texts[0]) {
        auto now = std::chrono::system_clock::now();
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()) % 1000;
        auto timer = std::chrono::system_clock::to_time_t(now);
        std::tm* tm = std::localtime(&timer);
        char buf[64];
        snprintf(buf, sizeof(buf), "%02d:%02d:%02d.%03lld",
            tm->tm_hour, tm->tm_min, tm->tm_sec, static_cast<long long>(ms.count()));
        strncpy(texts[0], buf, 255);
    }
}

static void OnBuildSkeleton(double t, SkeletonPose* pose, uint32_t joint_count, void*) {
    pose->layoutId = 0;
    pose->layoutVersion = 1;
    pose->rootTransform = {0, 1.5f, 0, 0, 0, 0, 1};

    for (uint32_t j = 0; j < joint_count && j < 6; ++j) {
        pose->joints[j].id = j;
        pose->joints[j].transform = {0,0,0, 0,0,0,1};
    }

    auto makeSway = [](float angleRad) -> Transform {
        float ha = angleRad * 0.5f;
        return {0,0,0, 0, std::sin(ha), 0, std::cos(ha)};
    };
    auto makeTilt = [](float angleRad) -> Transform {
        float ha = angleRad * 0.5f;
        return {0,0,0, std::sin(ha), 0, 0, std::cos(ha)};
    };

    float sway1 = 0.25f * (float)std::sin(t * 1.5f);
    float sway2 = 0.20f * (float)std::sin(t * 1.5f);
    float head  = 0.30f * (float)std::sin(t * 0.8f);
    float armL  = 1.20f * (float)std::sin(t * 2.0f);
    float armR  = 1.20f * (float)std::sin(t * 2.0f + 3.14f);

    if (joint_count > 1) pose->joints[1].transform = makeSway(sway1);
    if (joint_count > 2) pose->joints[2].transform = makeSway(sway2);
    if (joint_count > 3) pose->joints[3].transform = makeTilt(head);
    if (joint_count > 4) pose->joints[4].transform = makeTilt(armL);
    if (joint_count > 5) pose->joints[5].transform = makeTilt(armR);
}

static void OnFrameAck(const CameraResponseData* ack, void*) {
    static int frame = 0;
    if (++frame <= 10 || frame % 120 == 0)
        fprintf(stderr, "  [frame] t=%.3f camera(id=%llu x=%.2f y=%.2f z=%.2f)\n",
            ack->tTracked, ack->camera.id, ack->camera.x, ack->camera.y, ack->camera.z);
}

static void OnProfiling(const char* json, void*) {
    static int counter = 0;
    if (++counter % 120 != 1) return;
    auto j = nlohmann::json::parse(json);
    float ft = 0, gt = 0, at = 0;
    for (const auto& e : j["entries"]) {
        std::string n = e.value("name", "");
        if (n == "Frame Time")      ft = e.value("value", 0.0f);
        else if (n == "GPU Time")   gt = e.value("value", 0.0f);
        else if (n == "Await Time") at = e.value("value", 0.0f);
    }
    float fps = ft > 0.0f ? 1000.0f / ft : 0.0f;
    fprintf(stderr, "  [prof] frame=%.1fms (%.0ffps) gpu=%.1fms await=%.1fms\n",
        ft, fps, gt, at);
}

// -- nDisplay config ----------------------------------------------------

static int WindowW(const std::vector<Viewport>& vps) {
    int w = 0;
    for (const auto& vp : vps) w = (std::max)(w, vp.x + vp.w);
    return w;
}

static int WindowH(const std::vector<Viewport>& vps) {
    int h = 0;
    for (const auto& vp : vps) h = (std::max)(h, vp.y + vp.h);
    return h;
}

static nlohmann::json GenerateNdisplayConfig(const std::vector<Viewport>& vps,
                                             const std::string& node_name) {
    ndisplay::Configuration cfg;
    cfg.description = "rs-client external-tick session";
    cfg.override_viewports_from_external_config = true;

    ndisplay::Node node;
    node.name = node_name;
    node.host = "127.0.0.1";
    node.window = {0, 0, WindowW(vps), WindowH(vps)};

    for (const auto& vp : vps) {
        ndisplay::Viewport v;
        v.name    = vp.name;
        v.region  = {vp.x, vp.y, vp.w, vp.h};
        v.allow_cross_gpu_transfer = true;
        v.projection.type        = ndisplay::ProjectionType::kCustom;
        v.projection.custom_type = "renderstream";
        node.viewports.push_back(v);
    }

    node.postprocess["rs"] = {"renderstream_capture", {}};
    cfg.nodes.push_back(node);

    cfg.primary_node.id = node_name;
    cfg.primary_node.port_cluster_sync        = 27010;
    cfg.primary_node.port_cluster_events_json  = 27012;
    cfg.primary_node.port_cluster_events_binary = 27013;

    cfg.network.connect_retries_amount      = "10";
    cfg.network.connect_retry_delay         = "1000";
    cfg.network.game_start_barrier_timeout  = "1";
    cfg.network.frame_start_barrier_timeout = "1";
    cfg.network.frame_end_barrier_timeout   = "1";
    cfg.network.render_sync_barrier_timeout = "1";
    cfg.render_sync_policy = "None";
    cfg.input_sync_policy  = "None";

    for (const auto& error : ndisplay::Validate(cfg)) {
        fprintf(stderr, "nDisplay config error: %s\n", error.c_str());
    }

    nlohmann::json result;
    ndisplay::to_json(result, cfg);
    return result;
}

// -- Main ---------------------------------------------------------------

int main(int argc, char* argv[]) {
    Options opt;
    bool show_help = false;
    std::string parse_error;
    if (!ParseOptions(argc, argv, opt, show_help, parse_error)) {
        fprintf(stderr, "Argument error: %s\n\n", parse_error.c_str());
        PrintUsage();
        return 2;
    }
    if (show_help) {
        PrintUsage();
        return 0;
    }

    fprintf(stderr, "=== nDisplay Launcher (external tick) ===\n");
    fprintf(stderr, "  tick port: %d  fps: %.1f\n", kTickPort, opt.fps);
    fprintf(stderr, "  engine:  %s\n", opt.engine_exe.c_str());
    fprintf(stderr, "  project: %s\n", opt.project_path.c_str());
    fprintf(stderr, "  node:    %s\n", opt.node_name.c_str());
    if (!opt.map_override.empty())
        fprintf(stderr, "  map:     %s\n", opt.map_override.c_str());
    if (opt.dry_run)
        fprintf(stderr, "  mode:    dry-run (no UE launch)\n");
    fprintf(stderr, "\n");

    auto* client = CreateRenderStreamClient();

    // 1. Discover nodes
    fprintf(stderr, "Discovering nodes (timeout=%dms)...\n", opt.timeout_ms);
    struct NodeInfo { std::string name, ip; int port; };
    std::vector<NodeInfo> nodes;
    int node_count = client->Discover(opt.timeout_ms,
        [](const char* name, const char* ip, int port, void* ctx) -> int {
            static_cast<std::vector<NodeInfo>*>(ctx)->push_back({name, ip, port});
            return 0;
        }, &nodes);
    fprintf(stderr, "Found %d node(s)\n\n", node_count);

    if (node_count == 0) {
        fprintf(stderr, "No nodes found.\n");
        DestroyRenderStreamClient(client);
        return 1;
    }

    for (int i = 0; i < node_count; ++i) {
        const auto& n = nodes[i];
        fprintf(stderr, "-- Node %d: %s (%s:%d) --\n", i, n.name.c_str(), n.ip.c_str(), n.port);

        const char* host = n.ip.c_str();
        int port = n.port;

        // 2. Query node info
        int screen_w = 0, screen_h = 0;
        bool info_ok = false;
        NodeInfoCtx ni_ctx{&screen_w, &screen_h, &info_ok};
        client->LoadNodeInfo(host, port,
            [](const char* json, void* p) {
                auto* c = static_cast<NodeInfoCtx*>(p);
                auto info = nlohmann::json::parse(json);
                *c->w = info["displays"][0]["w"];
                *c->h = info["displays"][0]["h"];
                *c->ok = true;
            }, &ni_ctx);
        if (!info_ok) {
            fprintf(stderr, "  [ERROR] failed to get node info\n");
            continue;
        }
        std::vector<Viewport> vps;
        if (!opt.channel_override.empty()) {
            fprintf(stderr, "  single viewport %dx%d channel '%s'\n", screen_w, screen_h, opt.channel_override.c_str());
            vps.push_back({"layer0", opt.channel_override, 0, 0, screen_w, screen_h});
        } else {
            vps = BuildViewports(screen_w, screen_h);
        }

        // 3. Query schema + build defaults
        nlohmann::json schema_channels, schema_scenes;
        bool schema_ok = false;
        struct Ctx { nlohmann::json* ch; nlohmann::json* sc; bool* ok; };
        Ctx ctx{&schema_channels, &schema_scenes, &schema_ok};
        client->LoadSchema(host, port, opt.project_path.c_str(),
            [](const char* json, void* p) {
                auto* c = static_cast<Ctx*>(p);
                auto schema = nlohmann::json::parse(json);
                *c->ch = schema.value("channels", nlohmann::json::array());
                *c->sc = schema.value("scenes",   nlohmann::json::array());
                *c->ok = true;
            }, &ctx);
        if (!schema_ok) {
            fprintf(stderr, "  [ERROR] schema not found for %s\n",
                    opt.project_path.c_str());
            continue;
        }

        // 4. Validate channels (non-fatal warning)
        for (const auto& vp : vps) {
            bool found = false;
            for (const auto& ch : schema_channels)
                if (ch.get<std::string>() == vp.channel) { found = true; break; }
            if (!found)
                fprintf(stderr, "  [WARN] channel '%s' not in schema\n", vp.channel.c_str());
        }

        // 5. Build streams + launch
        nlohmann::json streams = nlohmann::json::array();
        for (const auto& vp : vps) {
            streams.push_back({
                {"name",      vp.name},
                {"channel",   vp.channel},
                {"width",     vp.w},
                {"height",    vp.h},
                {"viewpoint", CameraIndex(vp.channel)}
            });
        }

        auto ndisplay_json = GenerateNdisplayConfig(vps, opt.node_name);

        std::string scene_name = "Main";
        if (!schema_scenes.empty())
            scene_name = schema_scenes[0].value("name", "Main");

        const std::string map_path =
            opt.map_override.empty() ? ("/Game/Maps/" + scene_name) : opt.map_override;

        nlohmann::json launch_body;
        launch_body["engine_exe"] = opt.engine_exe;
        launch_body["project"]    = opt.project_path;
        launch_body["map"]        = map_path;
        launch_body["node_name"]  = opt.node_name;
        launch_body["ndisplay"]   = ndisplay_json;
        launch_body["streams"]    = streams;

        if (opt.dry_run) {
            fprintf(stderr, "  [dry-run] launch body:\n%s\n",
                    launch_body.dump(2).c_str());
            continue;
        }

        fprintf(stderr, "  Launching UE...\n"); fflush(stderr);
        int pid = client->LaunchUnrealEditor(host, port, launch_body.dump().c_str());
        if (pid == 0) {
            fprintf(stderr, "  [ERROR] launch rejected\n");
            continue;
        }
        fprintf(stderr, "  UE launched: pid=%d\n", pid);
        fflush(stderr);

        // 6. Build camera rigs
        fprintf(stderr, "  Building camera rigs...\n"); fflush(stderr);
        std::vector<CameraRig> rigs;
        if (!opt.no_cameras) {
            if (opt.static_camera && !opt.channel_override.empty()) {
                CameraRig rig;
                rig.SetLoop(true);
                rig.SetSensorSize(vps[0].w, vps[0].h);
                rig.AddSample(0.0, 0.0, 1.0, -4.0, -10.0, 0.0, 0.0, 54.4);
                rigs.push_back(rig);
            } else {
                rigs = BuildCameraRigs(vps);
            }
        }

        // 7. Frame data
        uint64_t scene_hash = client->SchemaHash();
        fprintf(stderr, "  schema hash=%llu\n",
            static_cast<unsigned long long>(scene_hash));
        fflush(stderr);

        client->SetCameras(nullptr, static_cast<uint32_t>(rigs.size()));
        // CameraRig evaluation is done in on_build_cameras callback below
        client->SetSchemaHash(scene_hash);
        if (opt.image_test) {
#if RS_HAS_IMAGE_TRANSPORT
            const uint32_t nimg = client->ImageParameterCount();
            fprintf(stderr, "  image params: %u\n", nimg);
            g_anim_phase = 0;
            ApplyTestImagePhase(client, 0);
            if (opt.image_animate) g_anim_client = client;
#else
            fprintf(stderr, "  [WARN] image transport code is stashed; --image-test disabled\n");
#endif
            fflush(stderr);
        }
        const char* text_init[] = {""};
        client->SetTexts(text_init, 1);
        client->SetFps(opt.fps);

        // Simple 6-joint skeleton
        {
            SkeletonJointDesc joints[6] = {};
            const uint64_t NO_PARENT = UINT64_MAX;
            Transform identity = {0,0,0, 0,0,0,1};
            joints[0] = {0, NO_PARENT, identity};
            joints[1] = {1, 0, {0,0,0.12f, 0,0,0,1}};
            joints[2] = {2, 1, {0,0,0.12f, 0,0,0,1}};
            joints[3] = {3, 2, {0,0,0.08f, 0,0,0,1}};
            joints[4] = {4, 2, {-0.08f,0,0.06f, 0,0,0,1}};
            joints[5] = {5, 2, {0.08f,0,0.06f, 0,0,0,1}};

            SkeletonLayout skel_layout = {1, joints};
            const char* joint_names[] = {
                "pelvis", "spine_01", "spine_02", "neck_01", "clavicle_l", "clavicle_r"
            };
            SkeletonJointPose initial_poses[6] = {};
            for (int i = 0; i < 6; ++i) {
                initial_poses[i].id = i;
                initial_poses[i].transform = identity;
            }
            SkeletonPose skel_pose = {0, 1, {0}, identity, initial_poses};
            client->SetSkeleton(&skel_layout, 6, joint_names, &skel_pose, 6);
        }

        // 9. Set callbacks
        {
            client->SetBuildParamsCallback(OnBuildParams, nullptr);
            client->SetBuildTextsCallback(OnBuildTexts, nullptr);
            client->SetBuildSkeletonCallback(OnBuildSkeleton, nullptr);
            client->SetFrameAckCallback(OnFrameAck, nullptr);
            client->SetProfilingCallback(OnProfiling, nullptr);
            client->SetBuildCamerasCallback([](double t, CameraData* cams, uint32_t n, void* ctx) {
                auto* rigs = static_cast<std::vector<CameraRig>*>(ctx);
                for (uint32_t i = 0; i < n && i < rigs->size(); ++i)
                    cams[i] = (*rigs)[i].Evaluate(t);
            }, &rigs);
        }

        // 10. Connect and run tick loop
        fprintf(stderr, "\n[RenderStreamClient] connecting to %s:%d...\n", n.ip.c_str(), kTickPort);
        fflush(stderr);

        if (!client->Connect(n.ip.c_str(), 30, kTickPort)) {
            fprintf(stderr, "  [ERROR] could not connect tick socket\n");
            continue;
        }

        client->Start();
    }

    DestroyRenderStreamClient(client);
    fprintf(stderr, "\nDone.\n");
    return 0;
}
