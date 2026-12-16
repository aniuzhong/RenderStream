#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <map>
#include <ranges>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace ndisplay {


// C++ data model for the nDisplay JSON configuration format "5.00" (json500):
//   Engine/Plugins/Runtime/nDisplay/Source/DisplayClusterConfiguration/Private/
//       Formats/JSON500/DisplayClusterConfigurationJsonTypes_500.h
//
// The 5.00 schema is shared by UE 5.7, 5.8 and 5.9 (the parser, the type layout and
// the enum strings are identical in those releases), so a single model covers all of
// them. The scheme marker checked by UE's VersionChecker is "5.00".
//
// Field defaults below mirror what the nDisplay editor produces for a new cluster
// node/viewport, which is not always what UE's JSON importer uses when a key is
// absent (see the JSON import integration below). Serialization always writes
// every schema key, so the file never relies on UE's JSON-struct defaults.
//
// Minimal usage (everything except the required bits keeps its default):
//
//   Configuration cfg;
//   Node node;
//   node.name = "node0";
//   node.host = "127.0.0.1";
//   Viewport viewport;
//   viewport.name = "vp0";
//   viewport.region = {0, 0, 1920, 1080};
//   viewport.projection.type = ProjectionType::kCustom;
//   viewport.projection.custom_type = "renderstream";
//   node.viewports.push_back(viewport);
//   cfg.nodes.push_back(node);
//   cfg.primary_node.id = node.name;
//   cfg.override_viewports_from_external_config = true;  // viewport.camera stays empty
//   if (auto errors = Validate(cfg); !errors.empty()) { ... }
//   ToFile(cfg, "cluster.ndisplay");

// -- Geometric primitives -------------------------------------------------

struct Vec3 {
    float x = 0.0F;
    float y = 0.0F;
    float z = 0.0F;
};

struct Rot3 {
    float pitch = 0.0F;
    float yaw     = 0.0F;
    float roll    = 0.0F;
};

struct Size {
    float w = 0.0F;
    float h = 0.0F;
};

struct Rect {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
};

struct Window {
    int x = 0;
    int y = 0;
    int w = 1920;
    int h = 1080;
};

// -- Enums ----------------------------------------------------------------

enum class StereoOffset {
    kNone,
    kLeft,
    kRight,
};

// Projection policy types known to nDisplay. Anything else is kCustom and the
// custom_type string is registered by a plugin (e.g. "renderstream").
enum class ProjectionType {
    kSimple,
    kEasyBlend,
    kMesh,
    kCustom,
};

// EDisplayClusterConfigurationViewportOverscanMode.
enum class OverscanMode {
    kPercent,
    kPixels,
};

// EDisplayClusterConfigurationFramePostProcess_OutputRemapSource.
enum class OutputRemapSource {
    kMesh,
    kFile,
};

// -- Scene layer ----------------------------------------------------------

struct Xform {
    std::string name;
    std::string parent_id;
    Vec3        location;
    Rot3        rotation;
};

struct Screen {
    std::string name;
    std::string parent_id;
    Size        size{100.0F, 100.0F};  // editor default
    Vec3        location;
    Rot3        rotation;
};

struct Camera {
    std::string  name;
    std::string  parent_id;
    Vec3         location;
    Rot3         rotation;
    float        interpupillary_distance = 6.4F;
    bool         swap_eyes               = false;
    StereoOffset stereo_offset           = StereoOffset::kNone;
};

// -- Projection -----------------------------------------------------------

using CustomParams = std::map<std::string, std::string>;

struct ProjectionPolicy {
    ProjectionType  type                = ProjectionType::kSimple;
    std::string     screen_ref;                                     // simple
    std::string     file_path;                                      // easyblend
    std::string     origin_ref;                                     // easyblend (required at runtime)
    float           scale               = 1.0F;                     // easyblend (UE default)
    std::string     mesh_component;                                 // mesh

    std::string   custom_type;                                      // kCustom
    CustomParams  custom_params;                                    // kCustom + extras
};

// -- Post-process ---------------------------------------------------------

struct PostProcessEntry {
    std::string  type;
    CustomParams params;
};

// -- Cluster layer --------------------------------------------------------

struct Overscan {
    bool         enabled  = false;
    OverscanMode mode     = OverscanMode::kPercent;
    // The 5.00 schema stores these as int32 even though the editor type is float.
    int          left     = 0;
    int          right    = 0;
    int          top      = 0;
    int          bottom   = 0;
    bool         oversize = true;
};

// Frame post-process output remapping for the whole cluster node.
struct OutputRemap {
    bool               enabled          = false;
    OutputRemapSource  source           = OutputRemapSource::kMesh;
    std::string        static_mesh_asset;
    std::string        external_file;
};

struct Viewport {
    std::string      name;
    // May be empty when Configuration::override_viewports_from_external_config is
    // set: RenderStream then drives the viewports at runtime and Validate accepts a
    // missing camera.
    std::string      camera_ref;
    Rect             region;
    ProjectionPolicy projection;
    float            buffer_ratio             = 1.0F;
    int              gpu_index                = -1;
    // Present in the 5.00 schema, but no UE 5.7-5.9 JSON500 parser or exporter reads
    // it. UE 5.9 has bEnableCrossGPUTransfer in its editor type but never maps it to
    // JSON, so the key is inert. Kept for schema fidelity only.
    bool             allow_cross_gpu_transfer = true;
    // Same as above: written by older exporters, read by nobody in 5.7-5.9.
    bool             is_shared                = false;
    Overscan         overscan;
};

struct Node {
    std::string           name;
    std::string           host;
    Window                window;
    bool                  sound           = false;
    bool                  full_screen     = false;
    bool                  render_headless = false;
    int                   graphics_adapter = -1;
    bool                  texture_share   = false;
    std::vector<Viewport> viewports;
    std::map<std::string, PostProcessEntry> postprocess;
    OutputRemap           output_remap;
};

// -- Top-level ------------------------------------------------------------

struct PrimaryNode {
    std::string id;
    int         port_cluster_sync          = 41001;
    int         port_cluster_events_json   = 41003;
    int         port_cluster_events_binary = 41004;
};

// 5.7+ failover settings (FDisplayClusterConfigurationFailoverSettings_500).
// The legacy "failoverPolicy" string is not read by 5.7-5.9 parsers.
struct Failover {
    bool                     enabled = false;
    std::vector<std::string> primary_backups;
    std::vector<std::string> critical_nodes;
};

struct Diagnostics {
    bool  simulate_lag = false;
    float min_lag_time = 0.01F;
    float max_lag_time = 0.3F;
};

// Values are strings in the JSON schema (TMap<FString, FString>).
struct NetworkSettings {
    std::string connect_retries_amount      = "300";
    std::string connect_retry_delay         = "1000";
    std::string game_start_barrier_timeout  = "3600000";
    std::string frame_start_barrier_timeout = "1800000";
    std::string frame_end_barrier_timeout   = "1800000";
    std::string render_sync_barrier_timeout = "1800000";
};

struct Configuration {
    std::string description;
    std::string asset_path;

    std::vector<Xform>  xforms;
    std::vector<Screen> screens;
    std::vector<Camera> cameras;

    std::vector<Node> nodes;
    PrimaryNode       primary_node;
    NetworkSettings   network;

    // Render/input sync policy "type" + "parameters" (e.g. swap_group).
    std::string  render_sync_policy = "ethernet";
    CustomParams render_sync_params;
    std::string  input_sync_policy  = "ReplicatePrimary";
    CustomParams input_sync_params;

    // "misc" block.
    bool  follow_local_player_camera               = false;
    bool  exit_on_esc                              = true;
    bool  override_viewports_from_external_config  = false;
    bool  override_transforms_from_external_config = false;
    float cluster_outer_viewports_buffer_ratio     = 1.0F;

    Failover    failover;
    Diagnostics diagnostics;
    CustomParams custom_params;
};

// Returns human readable problems with a configuration. An empty result means the
// configuration is structurally valid for nDisplay (names, references, ranges and
// required fields). Serialization itself does not validate.
std::vector<std::string> Validate(const Configuration& cfg);

// -- Serialization API ---------------------------------------------------
//
// Serialization and parsing go through nlohmann::json ADL integration:
//   nlohmann::json j = cfg;
//   nlohmann::ordered_json oj = cfg;  // preserves the schema key order
//   ndisplay::Configuration parsed = j.get<ndisplay::Configuration>();
// The import integration throws std::runtime_error with the same message that
// FromFile reports through *error.

// Writes cfg as tab-indented JSON (same layout as UE). Throws
// std::runtime_error when the path does not end in ".ndisplay" (UE's VersionChecker
// selects the import format from the extension) or when the file cannot be written.
void ToFile(const Configuration& cfg, const std::string& path);

// Parses a .ndisplay document (either the whole {"nDisplay": {...}} container or the
// inner object). The "version" key is required and must be exactly "5.00", matching
// UE's VersionChecker.
//
// Missing keys fall back to the JSON500 struct defaults, i.e. what UE's importer
// uses when a key is absent - not the editor defaults used by Configuration's field
// initializers. Example: absent "sound" becomes true because
// FDisplayClusterConfigurationJsonClusterNode_500 defaults it to true, while a fresh
// editor node is created with sound disabled.
//
// Object keys are matched case-insensitively, mirroring UE's TMap<FString, ...>
// lookup. Values of the wrong JSON type are rejected the same way
// FJsonObjectConverter fails the whole import; "out" is left untouched on failure.
bool FromFile(const std::string& path, Configuration& out, std::string* error = nullptr);


namespace detail {

// -- Small helpers --------------------------------------------------------

inline char ToLowerChar(char c) {
    return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
}

inline std::string ToLower(std::string text) {
    std::ranges::transform(text, text.begin(), ToLowerChar);
    return text;
}

inline std::string FormatFloat(float v) {
    std::string s = std::to_string(v);
    auto dot = s.find('.');
    if (dot != std::string::npos) {
        auto last = s.find_last_not_of('0');
        if (last != std::string::npos) {
            s.erase(last + 1);
            if (s.back() == '.') s.pop_back();
        }
    }
    return s;
}

inline void WriteVec3(nlohmann::ordered_json& obj, const Vec3& v) {
    obj["x"] = v.x;
    obj["y"] = v.y;
    obj["z"] = v.z;
}

inline void WriteRot3(nlohmann::ordered_json& obj, const Rot3& r) {
    obj["pitch"] = r.pitch;
    obj["yaw"] = r.yaw;
    obj["roll"] = r.roll;
}

inline nlohmann::ordered_json XformToJson(const Xform& xf) {
    nlohmann::ordered_json j;
    j["parentId"] = xf.parent_id;
    WriteVec3(j["location"], xf.location);
    WriteRot3(j["rotation"], xf.rotation);
    return j;
}

inline nlohmann::ordered_json ScreenToJson(const Screen& sc) {
    nlohmann::ordered_json j;
    nlohmann::ordered_json size;
    size["width"] = sc.size.w;
    size["height"] = sc.size.h;
    j["size"] = size;
    j["parentId"] = sc.parent_id;
    WriteVec3(j["location"], sc.location);
    WriteRot3(j["rotation"], sc.rotation);
    return j;
}

inline nlohmann::ordered_json CameraToJson(const Camera& cam) {
    nlohmann::ordered_json j;
    j["interpupillaryDistance"] = cam.interpupillary_distance;
    j["swapEyes"] = cam.swap_eyes;
    switch (cam.stereo_offset) {
        case StereoOffset::kNone:  j["stereoOffset"] = "none";  break;
        case StereoOffset::kLeft:  j["stereoOffset"] = "left";  break;
        case StereoOffset::kRight: j["stereoOffset"] = "right"; break;
    }
    j["parentId"] = cam.parent_id;
    WriteVec3(j["location"], cam.location);
    WriteRot3(j["rotation"], cam.rotation);
    return j;
}

inline nlohmann::ordered_json OverscanToJson(const Overscan& os) {
    nlohmann::ordered_json j;
    j["bEnabled"] = os.enabled;
    j["mode"] = (os.mode == OverscanMode::kPixels) ? "pixels" : "percent";
    j["left"] = os.left;
    j["right"] = os.right;
    j["top"] = os.top;
    j["bottom"] = os.bottom;
    j["oversize"] = os.oversize;
    return j;
}

inline nlohmann::ordered_json OutputRemapToJson(const OutputRemap& remap) {
    nlohmann::ordered_json j;
    j["bEnable"] = remap.enabled;
    j["dataSource"] = (remap.source == OutputRemapSource::kFile) ? "file" : "mesh";
    j["staticMeshAsset"] = remap.static_mesh_asset;
    j["externalFile"] = remap.external_file;
    return j;
}

inline nlohmann::ordered_json ProjectionToJson(const ProjectionPolicy& proj) {
    nlohmann::ordered_json j;
    nlohmann::ordered_json params = nlohmann::ordered_json::object();
    switch (proj.type) {
        case ProjectionType::kSimple:
            j["type"] = "simple";
            params["screen"] = proj.screen_ref;
            break;
        case ProjectionType::kEasyBlend:
            j["type"] = "easyblend";
            params["file"] = proj.file_path;
            params["origin"] = proj.origin_ref;
            params["scale"] = FormatFloat(proj.scale);
            break;
        case ProjectionType::kMesh:
            j["type"] = "mesh";
            params["mesh_component"] = proj.mesh_component;
            break;
        case ProjectionType::kCustom:
            j["type"] = proj.custom_type;
            break;
    }
    // Extra policy parameters (for kCustom all of them, otherwise the ones read
    // back by Parse). They never replace the fields above.
    for (const auto& [key, value] : proj.custom_params) {
        if (!params.contains(key)) {
            params[key] = value;
        }
    }
    j["parameters"] = params;
    return j;
}

inline nlohmann::ordered_json ViewportToJson(const Viewport& vp) {
    nlohmann::ordered_json j;
    j["camera"] = vp.camera_ref;
    j["bufferRatio"] = vp.buffer_ratio;
    j["gPUIndex"] = vp.gpu_index;
    j["allowCrossGPUTransfer"] = vp.allow_cross_gpu_transfer;
    j["isShared"] = vp.is_shared;
    j["overscan"] = OverscanToJson(vp.overscan);
    nlohmann::ordered_json region;
    region["x"] = vp.region.x;
    region["y"] = vp.region.y;
    region["w"] = vp.region.w;
    region["h"] = vp.region.h;
    j["region"] = region;
    j["projectionPolicy"] = ProjectionToJson(vp.projection);
    return j;
}

inline nlohmann::ordered_json NodeToJson(const Node& node) {
    nlohmann::ordered_json j;
    j["host"] = node.host;
    j["sound"] = node.sound;
    j["fullScreen"] = node.full_screen;
    j["renderHeadless"] = node.render_headless;
    j["graphicsAdapter"] = node.graphics_adapter;
    j["textureShare"] = node.texture_share;
    nlohmann::ordered_json win;
    win["x"] = node.window.x;
    win["y"] = node.window.y;
    win["w"] = node.window.w;
    win["h"] = node.window.h;
    j["window"] = win;

    nlohmann::ordered_json pp = nlohmann::ordered_json::object();
    for (const auto& [name, entry] : node.postprocess) {
        nlohmann::ordered_json e;
        e["type"] = entry.type;
        e["parameters"] = entry.params;
        pp[name] = e;
    }
    j["postprocess"] = pp;

    nlohmann::ordered_json vps = nlohmann::ordered_json::object();
    for (const auto& vp : node.viewports) {
        vps[vp.name] = ViewportToJson(vp);
    }
    j["viewports"] = vps;
    j["outputRemap"] = OutputRemapToJson(node.output_remap);
    return j;
}

inline nlohmann::ordered_json PolicyToJson(const std::string& type, const CustomParams& params) {
    nlohmann::ordered_json j;
    j["type"] = type;
    j["parameters"] = params;
    return j;
}

inline nlohmann::ordered_json NetworkToJson(const NetworkSettings& net) {
    nlohmann::ordered_json j;
    j["ConnectRetriesAmount"] = net.connect_retries_amount;
    j["ConnectRetryDelay"] = net.connect_retry_delay;
    j["GameStartBarrierTimeout"] = net.game_start_barrier_timeout;
    j["FrameStartBarrierTimeout"] = net.frame_start_barrier_timeout;
    j["FrameEndBarrierTimeout"] = net.frame_end_barrier_timeout;
    j["RenderSyncBarrierTimeout"] = net.render_sync_barrier_timeout;
    return j;
}

inline nlohmann::ordered_json FailoverToJson(const Failover& failover) {
    nlohmann::ordered_json j;
    j["bEnabled"] = failover.enabled;
    j["primaryBackups"] = failover.primary_backups;
    j["criticalNodes"] = failover.critical_nodes;
    return j;
}

// -- Parsing helpers ------------------------------------------------------

inline const nlohmann::json& EmptyObject() {
    static const nlohmann::json kEmpty = nlohmann::json::object();
    return kEmpty;
}

inline bool EqualsIgnoreCase(std::string_view a, std::string_view b) {
    return std::ranges::equal(a, b, std::equal_to{}, ToLowerChar, ToLowerChar);
}

inline bool EndsWithIgnoreCase(std::string_view text, std::string_view suffix) {
    return text.size() >= suffix.size() &&
           EqualsIgnoreCase(text.substr(text.size() - suffix.size()), suffix);
}

// UE matches JSON object keys against UPROPERTY names through a TMap<FString, ...>
// whose hash and equality are case-insensitive. Mirror that here so keys written by
// older exporters ("GPUIndex", "ClusterOuterViewportsBufferRatio") are still read.
inline nlohmann::json::const_iterator FindKey(const nlohmann::json& obj, const char* key) {
    auto exact = obj.find(key);
    if (exact != obj.end()) {
        return exact;
    }
    for (auto it = obj.begin(); it != obj.end(); ++it) {
        if (EqualsIgnoreCase(it.key(), key)) {
            return it;
        }
    }
    return obj.end();
}

inline const nlohmann::json& ObjectAt(const nlohmann::json& parent, const char* key) {
    if (!parent.is_object()) {
        return EmptyObject();
    }
    const auto it = FindKey(parent, key);
    if (it == parent.end() || it->is_null()) {
        return EmptyObject();
    }
    if (!it->is_object()) {
        throw std::runtime_error(std::string("expected a JSON object for key '") + key +
                                 "'");
    }
    return *it;
}

inline const nlohmann::json& ArrayAt(const nlohmann::json& parent, const char* key) {
    static const nlohmann::json kEmpty = nlohmann::json::array();
    if (!parent.is_object()) {
        return kEmpty;
    }
    const auto it = FindKey(parent, key);
    if (it == parent.end() || it->is_null()) {
        return kEmpty;
    }
    if (!it->is_array()) {
        throw std::runtime_error(std::string("expected a JSON array for key '") + key +
                                 "'");
    }
    return *it;
}

template <typename T>
inline T ValueOr(const nlohmann::json& obj, const char* key, T fallback) {
    if (!obj.is_object()) {
        return fallback;
    }
    const auto it = FindKey(obj, key);
    if (it == obj.end() || it->is_null()) {
        return fallback;
    }
    return it->get<T>();
}

inline Vec3 ReadVec3(const nlohmann::json& obj) {
    Vec3 v;
    v.x = ValueOr<float>(obj, "x", 0.0F);
    v.y = ValueOr<float>(obj, "y", 0.0F);
    v.z = ValueOr<float>(obj, "z", 0.0F);
    return v;
}

inline Rot3 ReadRot3(const nlohmann::json& obj) {
    Rot3 r;
    r.pitch = ValueOr<float>(obj, "pitch", 0.0F);
    r.yaw = ValueOr<float>(obj, "yaw", 0.0F);
    r.roll = ValueOr<float>(obj, "roll", 0.0F);
    return r;
}

inline std::map<std::string, std::string> StringMap(const nlohmann::json& obj) {
    std::map<std::string, std::string> out;
    for (const auto& [key, value] : obj.items()) {
        // The schema declares TMap<FString, FString>; anything else is a type error.
        out.emplace(key, value.get<std::string>());
    }
    return out;
}

inline std::vector<std::string> StringArray(const nlohmann::json& array) {
    std::vector<std::string> out;
    if (!array.is_array()) {
        return out;
    }
    out.reserve(array.size());
    for (const auto& item : array) {
        out.push_back(item.get<std::string>());
    }
    return out;
}

inline float ParseFloatOr(const std::string& text, float fallback) {
    if (text.empty()) {
        return fallback;
    }
    char* end = nullptr;
    const float value = std::strtof(text.c_str(), &end);
    if (end == nullptr || *end != '\0') {
        return fallback;
    }
    return value;
}

inline StereoOffset ParseStereoOffset(std::string_view value) {
    if (EqualsIgnoreCase(value, "left")) return StereoOffset::kLeft;
    if (EqualsIgnoreCase(value, "right")) return StereoOffset::kRight;
    return StereoOffset::kNone;
}

inline OverscanMode ParseOverscanMode(std::string_view value) {
    return EqualsIgnoreCase(value, "pixels") ? OverscanMode::kPixels
                                             : OverscanMode::kPercent;
}

inline void ReadProjection(const nlohmann::json& policy, ProjectionPolicy& out) {
    const std::string type = ValueOr<std::string>(policy, "type", "");
    const nlohmann::json& params = ObjectAt(policy, "parameters");

    out.custom_params = StringMap(params);
    auto take = [&out](const char* key) {
        std::string value;
        const auto it = out.custom_params.find(key);
        if (it != out.custom_params.end()) {
            value = it->second;
            out.custom_params.erase(it);
        }
        return value;
    };

    if (EqualsIgnoreCase(type, "simple")) {
        out.type = ProjectionType::kSimple;
        out.screen_ref = take("screen");
    } else if (EqualsIgnoreCase(type, "easyblend")) {
        out.type = ProjectionType::kEasyBlend;
        out.file_path = take("file");
        out.origin_ref = take("origin");
        out.scale = ParseFloatOr(take("scale"), 1.0F);
    } else if (EqualsIgnoreCase(type, "mesh")) {
        out.type = ProjectionType::kMesh;
        out.mesh_component = take("mesh_component");
    } else {
        // Registered custom policy (e.g. "renderstream") or unknown type; keep the
        // original spelling and every parameter.
        out.type = ProjectionType::kCustom;
        out.custom_type = type;
    }
}

inline nlohmann::ordered_json Serialize(const Configuration& cfg) {
    nlohmann::ordered_json root;
    root["description"] = cfg.description;
    root["version"] = "5.00";
    root["assetPath"] = cfg.asset_path;

    // misc
    nlohmann::ordered_json misc;
    misc["bFollowLocalPlayerCamera"] = cfg.follow_local_player_camera;
    misc["bExitOnEsc"] = cfg.exit_on_esc;
    misc["bOverrideViewportsFromExternalConfig"] = cfg.override_viewports_from_external_config;
    misc["bOverrideTransformsFromExternalConfig"] = cfg.override_transforms_from_external_config;
    misc["clusterOuterViewportsBufferRatio"] = cfg.cluster_outer_viewports_buffer_ratio;
    root["misc"] = misc;

    // scene
    nlohmann::ordered_json scene;
    nlohmann::ordered_json xforms = nlohmann::ordered_json::object();
    for (const auto& xf : cfg.xforms) {
        xforms[xf.name] = XformToJson(xf);
    }
    scene["xforms"] = xforms;

    nlohmann::ordered_json cameras = nlohmann::ordered_json::object();
    for (const auto& cam : cfg.cameras) {
        cameras[cam.name] = CameraToJson(cam);
    }
    scene["cameras"] = cameras;

    nlohmann::ordered_json screens = nlohmann::ordered_json::object();
    for (const auto& sc : cfg.screens) {
        screens[sc.name] = ScreenToJson(sc);
    }
    scene["screens"] = screens;
    root["scene"] = scene;

    // cluster
    nlohmann::ordered_json cluster;
    nlohmann::ordered_json primary;
    primary["id"] = cfg.primary_node.id;
    nlohmann::ordered_json ports;
    ports["ClusterSync"] = cfg.primary_node.port_cluster_sync;
    ports["ClusterEventsJson"] = cfg.primary_node.port_cluster_events_json;
    ports["ClusterEventsBinary"] = cfg.primary_node.port_cluster_events_binary;
    primary["ports"] = ports;
    cluster["primaryNode"] = primary;

    nlohmann::ordered_json sync;
    sync["renderSyncPolicy"] = PolicyToJson(cfg.render_sync_policy, cfg.render_sync_params);
    sync["inputSyncPolicy"] = PolicyToJson(cfg.input_sync_policy, cfg.input_sync_params);
    cluster["sync"] = sync;

    cluster["network"] = NetworkToJson(cfg.network);
    cluster["failover"] = FailoverToJson(cfg.failover);

    nlohmann::ordered_json nodes = nlohmann::ordered_json::object();
    for (const auto& node : cfg.nodes) {
        nodes[node.name] = NodeToJson(node);
    }
    cluster["nodes"] = nodes;
    root["cluster"] = cluster;

    // customParameters
    root["customParameters"] = cfg.custom_params;

    // diagnostics
    nlohmann::ordered_json diag;
    diag["simulateLag"] = cfg.diagnostics.simulate_lag;
    diag["minLagTime"] = cfg.diagnostics.min_lag_time;
    diag["maxLagTime"] = cfg.diagnostics.max_lag_time;
    root["diagnostics"] = diag;

    nlohmann::ordered_json outer;
    outer["nDisplay"] = root;
    return outer;
}

}  // namespace

inline void ToFile(const Configuration& cfg, const std::string& path) {
    // UE's VersionChecker picks the import format from the file extension; anything
    // other than ".ndisplay" is rejected as an unknown config type.
    if (!detail::EndsWithIgnoreCase(path, ".ndisplay")) {
        throw std::runtime_error("nDisplay config path must end with '.ndisplay': '" +
                                 path + "'");
    }

    const auto doc = detail::Serialize(cfg);
    std::ofstream out(path, std::ios::binary);
    if (!out) {
        throw std::runtime_error("cannot open '" + path + "' for writing");
    }
    out << doc.dump(1, '\t');
    if (!out) {
        throw std::runtime_error("failed to write '" + path + "'");
    }
}

namespace detail {

inline bool Parse(const nlohmann::json& doc, Configuration& out, std::string* error) {
    try {
        auto fail = [error](std::string message) {
            if (error) *error = std::move(message);
            return false;
        };
        const nlohmann::json* root = &doc;
        if (doc.is_object()) {
            const auto inner = FindKey(doc, "nDisplay");
            if (inner != doc.end()) {
                if (!inner->is_object()) {
                    return fail("nDisplay must be a JSON object");
                }
                root = &*inner;
            }
        }
        if (!root->is_object()) {
            return fail("nDisplay config must be a JSON object");
        }

        Configuration cfg;

        if (FindKey(*root, "version") == root->end()) {
            return fail("missing nDisplay config version (expected '5.00')");
        }
        const std::string version = ValueOr<std::string>(*root, "version", "");
        if (version != "5.00") {
            return fail("unsupported nDisplay config version '" + version +
                        "' (expected '5.00')");
        }
        cfg.description = ValueOr<std::string>(*root, "description", "");
        cfg.asset_path = ValueOr<std::string>(*root, "assetPath", "");

        // misc (defaults match FDisplayClusterConfigurationJsonMisc_500)
        const nlohmann::json& misc = ObjectAt(*root, "misc");
        cfg.follow_local_player_camera =
                ValueOr<bool>(misc, "bFollowLocalPlayerCamera", false);
        cfg.exit_on_esc = ValueOr<bool>(misc, "bExitOnEsc", true);
        cfg.override_viewports_from_external_config =
                ValueOr<bool>(misc, "bOverrideViewportsFromExternalConfig", false);
        cfg.override_transforms_from_external_config =
                ValueOr<bool>(misc, "bOverrideTransformsFromExternalConfig", false);
        cfg.cluster_outer_viewports_buffer_ratio =
                ValueOr<float>(misc, "clusterOuterViewportsBufferRatio", 0.66F);

        // scene
        const nlohmann::json& scene = ObjectAt(*root, "scene");
        const nlohmann::json& xforms = ObjectAt(scene, "xforms");
        cfg.xforms.reserve(xforms.size());
        for (auto it = xforms.begin(); it != xforms.end(); ++it) {
            const nlohmann::json& item = it.value();
            if (!item.is_object()) {
                throw std::runtime_error("scene xform '" + it.key() +
                                         "' must be a JSON object");
            }
            Xform xf;
            xf.name = it.key();
            xf.parent_id = ValueOr<std::string>(item, "parentId", "");
            xf.location = ReadVec3(ObjectAt(item, "location"));
            xf.rotation = ReadRot3(ObjectAt(item, "rotation"));
            cfg.xforms.push_back(std::move(xf));
        }

        const nlohmann::json& screens = ObjectAt(scene, "screens");
        cfg.screens.reserve(screens.size());
        for (auto it = screens.begin(); it != screens.end(); ++it) {
            const nlohmann::json& item = it.value();
            if (!item.is_object()) {
                throw std::runtime_error("scene screen '" + it.key() +
                                         "' must be a JSON object");
            }
            const nlohmann::json& size = ObjectAt(item, "size");
            Screen sc;
            sc.name = it.key();
            sc.parent_id = ValueOr<std::string>(item, "parentId", "");
            sc.size.w = ValueOr<float>(size, "width", 1.0F);   // JSON500 default
            sc.size.h = ValueOr<float>(size, "height", 1.0F);  // JSON500 default
            sc.location = ReadVec3(ObjectAt(item, "location"));
            sc.rotation = ReadRot3(ObjectAt(item, "rotation"));
            cfg.screens.push_back(std::move(sc));
        }

        const nlohmann::json& cameras = ObjectAt(scene, "cameras");
        cfg.cameras.reserve(cameras.size());
        for (auto it = cameras.begin(); it != cameras.end(); ++it) {
            const nlohmann::json& item = it.value();
            if (!item.is_object()) {
                throw std::runtime_error("scene camera '" + it.key() +
                                         "' must be a JSON object");
            }
            Camera cam;
            cam.name = it.key();
            cam.parent_id = ValueOr<std::string>(item, "parentId", "");
            cam.location = ReadVec3(ObjectAt(item, "location"));
            cam.rotation = ReadRot3(ObjectAt(item, "rotation"));
            cam.interpupillary_distance =
                    ValueOr<float>(item, "interpupillaryDistance", 6.4F);
            cam.swap_eyes = ValueOr<bool>(item, "swapEyes", false);
            cam.stereo_offset =
                    ParseStereoOffset(ValueOr<std::string>(item, "stereoOffset", "none"));
            cfg.cameras.push_back(std::move(cam));
        }

        // cluster
        const nlohmann::json& cluster = ObjectAt(*root, "cluster");

        const nlohmann::json& primary = ObjectAt(cluster, "primaryNode");
        cfg.primary_node.id = ValueOr<std::string>(primary, "id", "");
        const nlohmann::json& ports = ObjectAt(primary, "ports");
        cfg.primary_node.port_cluster_sync = ValueOr<int>(ports, "ClusterSync", 41001);
        cfg.primary_node.port_cluster_events_json =
                ValueOr<int>(ports, "ClusterEventsJson", 41003);
        cfg.primary_node.port_cluster_events_binary =
                ValueOr<int>(ports, "ClusterEventsBinary", 41004);

        const nlohmann::json& sync = ObjectAt(cluster, "sync");
        const nlohmann::json& render_sync = ObjectAt(sync, "renderSyncPolicy");
        cfg.render_sync_policy = ValueOr<std::string>(render_sync, "type", "");
        cfg.render_sync_params = StringMap(ObjectAt(render_sync, "parameters"));
        const nlohmann::json& input_sync = ObjectAt(sync, "inputSyncPolicy");
        cfg.input_sync_policy = ValueOr<std::string>(input_sync, "type", "");
        cfg.input_sync_params = StringMap(ObjectAt(input_sync, "parameters"));

        const nlohmann::json& network = ObjectAt(cluster, "network");
        cfg.network.connect_retries_amount =
                ValueOr<std::string>(network, "ConnectRetriesAmount", "300");
        cfg.network.connect_retry_delay =
                ValueOr<std::string>(network, "ConnectRetryDelay", "1000");
        cfg.network.game_start_barrier_timeout =
                ValueOr<std::string>(network, "GameStartBarrierTimeout", "3600000");
        cfg.network.frame_start_barrier_timeout =
                ValueOr<std::string>(network, "FrameStartBarrierTimeout", "1800000");
        cfg.network.frame_end_barrier_timeout =
                ValueOr<std::string>(network, "FrameEndBarrierTimeout", "1800000");
        cfg.network.render_sync_barrier_timeout =
                ValueOr<std::string>(network, "RenderSyncBarrierTimeout", "1800000");

        const nlohmann::json& failover = ObjectAt(cluster, "failover");
        cfg.failover.enabled = ValueOr<bool>(failover, "bEnabled", false);
        cfg.failover.primary_backups = StringArray(ArrayAt(failover, "primaryBackups"));
        cfg.failover.critical_nodes = StringArray(ArrayAt(failover, "criticalNodes"));

        const nlohmann::json& nodes = ObjectAt(cluster, "nodes");
        cfg.nodes.reserve(nodes.size());
        for (auto it = nodes.begin(); it != nodes.end(); ++it) {
            const nlohmann::json& item = it.value();
            if (!item.is_object()) {
                throw std::runtime_error("cluster node '" + it.key() +
                                         "' must be a JSON object");
            }
            Node node;
            node.name = it.key();
            node.host = ValueOr<std::string>(item, "host", "");
            node.sound = ValueOr<bool>(item, "sound", true);  // JSON500 default
            node.full_screen = ValueOr<bool>(item, "fullScreen", false);
            node.render_headless = ValueOr<bool>(item, "renderHeadless", false);
            node.graphics_adapter = ValueOr<int>(item, "graphicsAdapter", -1);
            node.texture_share = ValueOr<bool>(item, "textureShare", false);

            const nlohmann::json& win = ObjectAt(item, "window");
            node.window.x = ValueOr<int>(win, "x", 0);
            node.window.y = ValueOr<int>(win, "y", 0);
            node.window.w = ValueOr<int>(win, "w", 0);
            node.window.h = ValueOr<int>(win, "h", 0);

            const nlohmann::json& viewports = ObjectAt(item, "viewports");
            node.viewports.reserve(viewports.size());
            for (auto vpIt = viewports.begin(); vpIt != viewports.end(); ++vpIt) {
                const nlohmann::json& vpJson = vpIt.value();
                if (!vpJson.is_object()) {
                    throw std::runtime_error("viewport '" + vpIt.key() +
                                             "' must be a JSON object");
                }
                Viewport vp;
                vp.name = vpIt.key();
                vp.camera_ref = ValueOr<std::string>(vpJson, "camera", "");
                vp.buffer_ratio = ValueOr<float>(vpJson, "bufferRatio", 1.0F);
                vp.gpu_index = ValueOr<int>(vpJson, "gPUIndex", 0);  // JSON500 default
                vp.allow_cross_gpu_transfer =
                        ValueOr<bool>(vpJson, "allowCrossGPUTransfer", false);
                vp.is_shared = ValueOr<bool>(vpJson, "isShared", false);

                const nlohmann::json& overscan = ObjectAt(vpJson, "overscan");
                vp.overscan.enabled = ValueOr<bool>(overscan, "bEnabled", false);
                vp.overscan.mode =
                        ParseOverscanMode(ValueOr<std::string>(overscan, "mode", ""));
                vp.overscan.left = ValueOr<int>(overscan, "left", 0);
                vp.overscan.right = ValueOr<int>(overscan, "right", 0);
                vp.overscan.top = ValueOr<int>(overscan, "top", 0);
                vp.overscan.bottom = ValueOr<int>(overscan, "bottom", 0);
                vp.overscan.oversize = ValueOr<bool>(overscan, "oversize", false);

                const nlohmann::json& region = ObjectAt(vpJson, "region");
                vp.region.x = ValueOr<int>(region, "x", 0);
                vp.region.y = ValueOr<int>(region, "y", 0);
                vp.region.w = ValueOr<int>(region, "w", 0);
                vp.region.h = ValueOr<int>(region, "h", 0);

                ReadProjection(ObjectAt(vpJson, "projectionPolicy"), vp.projection);
                node.viewports.push_back(std::move(vp));
            }

            const nlohmann::json& postprocess = ObjectAt(item, "postprocess");
            for (auto ppIt = postprocess.begin(); ppIt != postprocess.end(); ++ppIt) {
                const nlohmann::json& ppJson = ppIt.value();
                if (!ppJson.is_object()) {
                    throw std::runtime_error("postprocess '" + ppIt.key() +
                                             "' must be a JSON object");
                }
                PostProcessEntry entry;
                entry.type = ValueOr<std::string>(ppJson, "type", "");
                entry.params = StringMap(ObjectAt(ppJson, "parameters"));
                node.postprocess[ppIt.key()] = std::move(entry);
            }

            const nlohmann::json& remap = ObjectAt(item, "outputRemap");
            node.output_remap.enabled = ValueOr<bool>(remap, "bEnable", false);
            node.output_remap.source =
                    EqualsIgnoreCase(
                            ValueOr<std::string>(remap, "dataSource", "mesh"),
                            "file")
                            ? OutputRemapSource::kFile
                            : OutputRemapSource::kMesh;
            node.output_remap.static_mesh_asset =
                    ValueOr<std::string>(remap, "staticMeshAsset", "");
            node.output_remap.external_file =
                    ValueOr<std::string>(remap, "externalFile", "");

            cfg.nodes.push_back(std::move(node));
        }

        cfg.custom_params = StringMap(ObjectAt(*root, "customParameters"));

        const nlohmann::json& diag = ObjectAt(*root, "diagnostics");
        cfg.diagnostics.simulate_lag = ValueOr<bool>(diag, "simulateLag", false);
        cfg.diagnostics.min_lag_time = ValueOr<float>(diag, "minLagTime", 0.01F);
        cfg.diagnostics.max_lag_time = ValueOr<float>(diag, "maxLagTime", 0.3F);

        out = std::move(cfg);
        if (error) error->clear();
        return true;
    } catch (const std::exception& e) {
        if (error) *error = e.what();
        return false;
    }
}

}  // namespace

inline bool FromFile(const std::string& path, Configuration& out, std::string* error) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        if (error) *error = "cannot open '" + path + "'";
        return false;
    }
    nlohmann::json doc;
    try {
        in >> doc;
    } catch (const std::exception& e) {
        if (error) *error = e.what();
        return false;
    }
    return detail::Parse(doc, out, error);
}


namespace detail {

// UE turns node/viewport/camera/screen/xform names into UObject names, so keep them
// to a conservative identifier charset. Names are compared case-insensitively
// because FName hashing/comparison ignores case.
inline bool IsIdentifier(const std::string& text) {
    return !text.empty() &&
           std::ranges::all_of(text, [](unsigned char c) {
               return std::isalnum(c) != 0 || c == '_';
           });
}

inline bool IsUnsignedInteger(const std::string& text) {
    return !text.empty() &&
           std::ranges::all_of(text, [](unsigned char c) {
               return std::isdigit(c) != 0;
           });
}

// DisplayClusterConfigurationStrings::config::cluster::render_sync::*
// DisplayClusterRenderSyncPolicyFactoryInternal resolves exactly these four types.
inline bool IsKnownRenderSyncPolicy(std::string_view type) {
    constexpr auto kKnown = std::to_array<std::string_view>({
            "none", "ethernet", "ethernet_barrier", "nvidia",
    });
    return std::ranges::any_of(kKnown, [&](std::string_view policy) {
        return EqualsIgnoreCase(type, policy);
    });
}

// DisplayClusterConfigurationStrings::config::cluster::input_sync::*
inline bool IsKnownInputSyncPolicy(std::string_view type) {
    return EqualsIgnoreCase(type, "none") ||
           EqualsIgnoreCase(type, "replicateprimary");
}

inline void CheckPort(std::vector<std::string>& errors, const char* name, int port) {
    if (port <= 0 || port > 65535) {
        errors.push_back(std::string("primaryNode.ports.") + name +
                         " must be in [1, 65535], got " + std::to_string(port));
    }
}

inline void CheckNetworkSetting(std::vector<std::string>& errors, const char* key,
                         const std::string& value) {
    if (!IsUnsignedInteger(value)) {
        errors.push_back(std::string("network.") + key +
                         " must be an unsigned decimal string, got '" + value + "'");
    }
}

}  // namespace

inline std::vector<std::string> Validate(const Configuration& cfg) {
    using namespace detail;
    std::vector<std::string> errors;

    // ---- Scene components -------------------------------------------------
    std::set<std::string> scene_names;  // lower-case
    std::set<std::string> camera_names;
    std::set<std::string> screen_names;

    const auto add_scene_name = [&](const char* kind, const std::string& name,
                                    std::set<std::string>* typed) {
        if (!IsIdentifier(name)) {
            errors.push_back(std::string("scene ") + kind + " name '" + name +
                             "' must match [A-Za-z0-9_]+");
            return;
        }
        if (!scene_names.insert(ToLower(name)).second) {
            errors.push_back(std::string("duplicate scene component name '") + name +
                             "' (" + kind + ")");
            return;
        }
        if (typed != nullptr) {
            typed->insert(ToLower(name));
        }
    };

    for (const auto& xform : cfg.xforms) {
        add_scene_name("xform", xform.name, nullptr);
    }
    for (const auto& screen : cfg.screens) {
        add_scene_name("screen", screen.name, &screen_names);
    }
    for (const auto& camera : cfg.cameras) {
        add_scene_name("camera", camera.name, &camera_names);
    }

    const auto check_parent = [&](const char* kind, const std::string& name,
                                  const std::string& parent_id) {
        if (!parent_id.empty() &&
            scene_names.find(ToLower(parent_id)) == scene_names.end()) {
            errors.push_back(std::string("scene ") + kind + " '" + name +
                             "' references unknown parentId '" + parent_id + "'");
        }
    };
    for (const auto& xform : cfg.xforms) {
        check_parent("xform", xform.name, xform.parent_id);
    }
    for (const auto& screen : cfg.screens) {
        check_parent("screen", screen.name, screen.parent_id);
    }
    for (const auto& camera : cfg.cameras) {
        check_parent("camera", camera.name, camera.parent_id);
    }

    for (const auto& screen : cfg.screens) {
        if (screen.size.w <= 0.0F || screen.size.h <= 0.0F) {
            errors.push_back("scene screen '" + screen.name +
                             "' must have a positive size");
        }
    }

    // ---- Cluster ----------------------------------------------------------
    if (cfg.nodes.empty()) {
        errors.push_back("at least one cluster node is required");
    }

    std::set<std::string> node_names;  // lower-case
    for (const auto& node : cfg.nodes) {
        const std::string where = "node '" + node.name + "'";

        if (!IsIdentifier(node.name)) {
            errors.push_back(where + ": name must match [A-Za-z0-9_]+");
        } else if (!node_names.insert(ToLower(node.name)).second) {
            errors.push_back("duplicate node name '" + node.name + "'");
        }

        if (node.host.empty()) {
            errors.push_back(where + ": host is required");
        } else if (std::ranges::any_of(node.host, [](char c) {
                       return c == ' ' || c == '\t' || c == '\r' || c == '\n';
                   })) {
            errors.push_back(where + ": host must not contain whitespace");
        }

        if (!node.render_headless && (node.window.w <= 0 || node.window.h <= 0)) {
            errors.push_back(where +
                             ": window width and height must be positive unless "
                             "renderHeadless is set");
        }
        if (node.graphics_adapter < -1) {
            errors.push_back(where + ": graphicsAdapter must be >= -1");
        }

        std::set<std::string> viewport_names;  // lower-case
        for (const auto& viewport : node.viewports) {
            const std::string vw = where + " viewport '" + viewport.name + "'";

            if (!IsIdentifier(viewport.name)) {
                errors.push_back(vw + ": name must match [A-Za-z0-9_]+");
            } else if (!viewport_names.insert(ToLower(viewport.name)).second) {
                errors.push_back(where + ": duplicate viewport name '" +
                                 viewport.name + "'");
            }

            if (viewport.region.w <= 0 || viewport.region.h <= 0) {
                errors.push_back(vw +
                                 ": region width and height must be positive");
            }
            if (viewport.region.x < 0 || viewport.region.y < 0) {
                errors.push_back(vw + ": region origin must not be negative");
            }
            if (viewport.buffer_ratio <= 0.0F) {
                errors.push_back(vw + ": bufferRatio must be positive");
            }
            if (viewport.gpu_index < -1) {
                errors.push_back(vw + ": gPUIndex must be >= -1");
            }

            if (!viewport.camera_ref.empty() &&
                camera_names.find(ToLower(viewport.camera_ref)) == camera_names.end()) {
                errors.push_back(vw + ": references unknown camera '" +
                                 viewport.camera_ref + "'");
            } else if (viewport.camera_ref.empty() &&
                       !cfg.override_viewports_from_external_config) {
                errors.push_back(vw +
                                 ": camera is required unless "
                                 "overrideViewportsFromExternalConfig is enabled");
            }

            const ProjectionPolicy& projection = viewport.projection;
            switch (projection.type) {
                case ProjectionType::kSimple:
                    if (projection.screen_ref.empty()) {
                        errors.push_back(vw +
                                         ": simple projection requires screen_ref");
                    } else if (screen_names.find(ToLower(projection.screen_ref)) ==
                               screen_names.end()) {
                        errors.push_back(vw +
                                         ": simple projection references unknown screen '" +
                                         projection.screen_ref + "'");
                    }
                    break;
                case ProjectionType::kEasyBlend:
                    if (projection.file_path.empty()) {
                        errors.push_back(vw +
                                         ": easyblend projection requires file_path");
                    }
                    if (projection.scale <= 0.0F) {
                        errors.push_back(vw +
                                         ": easyblend projection scale must be positive");
                    }
                    if (projection.origin_ref.empty()) {
                        errors.push_back(vw +
                                         ": easyblend projection requires origin_ref");
                    } else if (scene_names.find(ToLower(projection.origin_ref)) ==
                               scene_names.end()) {
                        errors.push_back(vw +
                                         ": easyblend projection references unknown origin '" +
                                         projection.origin_ref + "'");
                    }
                    break;
                case ProjectionType::kMesh:
                    if (projection.mesh_component.empty()) {
                        errors.push_back(vw +
                                         ": mesh projection requires mesh_component");
                    }
                    break;
                case ProjectionType::kCustom:
                    if (projection.custom_type.empty()) {
                        errors.push_back(vw +
                                         ": custom projection requires custom_type");
                    }
                    break;
            }

            for (const auto& [key, value] : projection.custom_params) {
                if (key.empty()) {
                    errors.push_back(vw +
                                     ": projection parameter with empty name");
                }
                (void)value;
            }
        }

        for (const auto& [name, entry] : node.postprocess) {
            if (!IsIdentifier(name)) {
                errors.push_back(where + " postprocess '" + name +
                                 "': name must match [A-Za-z0-9_]+");
            }
            if (entry.type.empty()) {
                errors.push_back(where + " postprocess '" + name +
                                 "': type is required");
            }
        }

        if (node.output_remap.enabled) {
            if (node.output_remap.source == OutputRemapSource::kFile &&
                node.output_remap.external_file.empty()) {
                errors.push_back(where +
                                 ": outputRemap with dataSource 'file' requires "
                                 "external_file");
            }
            if (node.output_remap.source == OutputRemapSource::kMesh &&
                node.output_remap.static_mesh_asset.empty()) {
                errors.push_back(where +
                                 ": outputRemap with dataSource 'mesh' requires "
                                 "static_mesh_asset");
            }
        }
    }

    // ---- Primary node -----------------------------------------------------
    if (cfg.primary_node.id.empty()) {
        errors.push_back("primaryNode.id is required");
    } else if (node_names.find(ToLower(cfg.primary_node.id)) == node_names.end()) {
        errors.push_back("primaryNode.id '" + cfg.primary_node.id +
                         "' does not match any cluster node");
    }
    CheckPort(errors, "ClusterSync", cfg.primary_node.port_cluster_sync);
    CheckPort(errors, "ClusterEventsJson", cfg.primary_node.port_cluster_events_json);
    CheckPort(errors, "ClusterEventsBinary", cfg.primary_node.port_cluster_events_binary);
    if (cfg.primary_node.port_cluster_sync == cfg.primary_node.port_cluster_events_json ||
        cfg.primary_node.port_cluster_sync == cfg.primary_node.port_cluster_events_binary ||
        cfg.primary_node.port_cluster_events_json ==
                cfg.primary_node.port_cluster_events_binary) {
        errors.push_back("primaryNode.ports must be distinct");
    }

    // ---- Sync / network ---------------------------------------------------
    if (cfg.render_sync_policy.empty()) {
        errors.push_back("sync.renderSyncPolicy.type is required");
    } else if (!IsKnownRenderSyncPolicy(cfg.render_sync_policy)) {
        errors.push_back("sync.renderSyncPolicy.type '" + cfg.render_sync_policy +
                         "' is not a built-in nDisplay render sync policy");
    }
    if (cfg.input_sync_policy.empty()) {
        errors.push_back("sync.inputSyncPolicy.type is required");
    } else if (!IsKnownInputSyncPolicy(cfg.input_sync_policy)) {
        errors.push_back("sync.inputSyncPolicy.type '" + cfg.input_sync_policy +
                         "' is not a built-in nDisplay input sync policy");
    }

    CheckNetworkSetting(errors, "ConnectRetriesAmount", cfg.network.connect_retries_amount);
    CheckNetworkSetting(errors, "ConnectRetryDelay", cfg.network.connect_retry_delay);
    CheckNetworkSetting(errors, "GameStartBarrierTimeout",
                        cfg.network.game_start_barrier_timeout);
    CheckNetworkSetting(errors, "FrameStartBarrierTimeout",
                        cfg.network.frame_start_barrier_timeout);
    CheckNetworkSetting(errors, "FrameEndBarrierTimeout",
                        cfg.network.frame_end_barrier_timeout);
    CheckNetworkSetting(errors, "RenderSyncBarrierTimeout",
                        cfg.network.render_sync_barrier_timeout);

    // ---- Failover ---------------------------------------------------------
    for (const auto& backup : cfg.failover.primary_backups) {
        if (node_names.find(ToLower(backup)) == node_names.end()) {
            errors.push_back("failover.primaryBackups references unknown node '" +
                             backup + "'");
        } else if (ToLower(backup) == ToLower(cfg.primary_node.id)) {
            errors.push_back("failover.primaryBackups must not contain the primary "
                             "node itself");
        }
    }
    for (const auto& critical : cfg.failover.critical_nodes) {
        if (node_names.find(ToLower(critical)) == node_names.end()) {
            errors.push_back("failover.criticalNodes references unknown node '" +
                             critical + "'");
        }
    }

    // ---- Diagnostics ------------------------------------------------------
    if (cfg.diagnostics.min_lag_time < 0.0F || cfg.diagnostics.max_lag_time < 0.0F) {
        errors.push_back("diagnostics lag times must not be negative");
    } else if (cfg.diagnostics.min_lag_time > cfg.diagnostics.max_lag_time) {
        errors.push_back("diagnostics.minLagTime must be <= diagnostics.maxLagTime");
    }

    // ---- customParameters -------------------------------------------------
    for (const auto& [key, value] : cfg.custom_params) {
        if (key.empty()) {
            errors.push_back("customParameters contains an entry with an empty name");
        }
        (void)value;
    }

    return errors;
}

// nlohmann::json integration. Enables:
//   nlohmann::json j = cfg;
//   nlohmann::ordered_json oj = cfg;
//   ndisplay::Configuration cfg = j.get<ndisplay::Configuration>();
template <typename JsonType>
inline void to_json(JsonType& j, const Configuration& cfg) {
    j = JsonType(detail::Serialize(cfg));
}

template <typename JsonType>
inline void from_json(const JsonType& j, Configuration& cfg) {
    std::string error;
    if (!detail::Parse(j, cfg, &error)) {
        throw std::runtime_error(error);
    }
}

}  // namespace ndisplay
