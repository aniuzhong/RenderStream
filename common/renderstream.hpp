#pragma once

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <nlohmann/json.hpp>

#include "renderstream.h"

// ============================================================
// CameraData / ProjectionClipping - JSON serialization
// (global scope: the C types from renderstream.h live here)
// ============================================================

inline void to_json(nlohmann::json& j, const CameraData& cd) {
    j = {
        {"id",           cd.id},
        {"cameraHandle", cd.cameraHandle},
        {"x",            cd.x},
        {"y",            cd.y},
        {"z",            cd.z},
        {"rx",           cd.rx},
        {"ry",           cd.ry},
        {"rz",           cd.rz},
        {"focalLength",  cd.focalLength},
        {"sensorX",      cd.sensorX},
        {"sensorY",      cd.sensorY},
        {"cx",           cd.cx},
        {"cy",           cd.cy},
        {"nearZ",        cd.nearZ},
        {"farZ",         cd.farZ},
        {"orthoWidth",   cd.orthoWidth},
        {"aperture",     cd.aperture},
        {"focusDistance",cd.focusDistance},
    };
}

inline void from_json(const nlohmann::json& j, CameraData& cd) {
    cd.id               = j.value("id",            0ull);
    cd.cameraHandle     = j.value("cameraHandle",  0ull);
    cd.x                = j.value("x",             0.0f);
    cd.y                = j.value("y",             0.0f);
    cd.z                = j.value("z",             0.0f);
    cd.rx               = j.value("rx",            0.0f);
    cd.ry               = j.value("ry",            0.0f);
    cd.rz               = j.value("rz",            0.0f);
    cd.focalLength      = j.value("focalLength",   50.0f);
    cd.sensorX          = j.value("sensorX",       36.0f);
    cd.sensorY          = j.value("sensorY",       24.0f);
    cd.cx               = j.value("cx",            0.0f);
    cd.cy               = j.value("cy",            0.0f);
    cd.nearZ            = j.value("nearZ",         1.0f);
    cd.farZ             = j.value("farZ",          10000.0f);
    cd.orthoWidth       = j.value("orthoWidth",    0.0f);
    cd.aperture         = j.value("aperture",      0.0f);
    cd.focusDistance    = j.value("focusDistance", 0.0f);
}

inline void to_json(nlohmann::json& j, const ProjectionClipping& c) {
    j = {
        {"left",   c.left},
        {"right",  c.right},
        {"top",    c.top},
        {"bottom", c.bottom}
    };
}

inline void from_json(const nlohmann::json& j, ProjectionClipping& c) {
    c.left   = j.value("left",   0.0f);
    c.right  = j.value("right",  1.0f);
    c.top    = j.value("top",    0.0f);
    c.bottom = j.value("bottom", 1.0f);
}

// ============================================================
// CameraResponseData - JSON serialization
// ============================================================

inline void to_json(nlohmann::json& j, const CameraResponseData& crd) {
    j = {
        {"tTracked", crd.tTracked},
        {"camera",   crd.camera},
    };
}

inline void from_json(const nlohmann::json& j, CameraResponseData& crd) {
    crd.tTracked = j.value("tTracked", 0.0);
    if (j.contains("camera"))
        from_json(j["camera"], crd.camera);
}

// ============================================================
// ProfilingEntry - JSON serialization (outbound only)
// ============================================================

inline void to_json(nlohmann::json& j, const ProfilingEntry& pe) {
    j = {
        {"name",  pe.name ? pe.name : ""},
        {"value", pe.value},
    };
}

// ============================================================
// Shared helpers - flat C buffer conversion and JSON arrays
// ============================================================

namespace rs::detail {

inline size_t align_up(size_t offset, size_t alignment) {
    return (offset + alignment - 1) & ~(alignment - 1);
}

template <typename T>
inline void reserve_array(size_t& off, size_t count) {
    if (count == 0)
        return;
    off = align_up(off, alignof(T));
    off += count * sizeof(T);
}

inline void measure_c_str(size_t& off, std::string_view s) {
    if (!s.empty())
        off += s.size() + 1;
}

template <typename... Strings>
inline void measure_c_strs(size_t& off, const Strings&... strings) {
    (measure_c_str(off, strings), ...);
}

inline void reserve_string_array(size_t& off, const std::vector<std::string>& strings) {
    reserve_array<const char*>(off, strings.size());
    for (const auto& s : strings)
        measure_c_str(off, s);
}

template <typename T>
inline std::vector<T> read_json_array(const nlohmann::json& j, const char* key) {
    auto it = j.find(key);
    if (it == j.end() || !it->is_array())
        return {};
    return *it
         | std::views::transform([](const nlohmann::json& e) { return e.get<T>(); })
         | std::ranges::to<std::vector<T>>();
}

template <typename T, typename Fn>
inline std::vector<T> read_json_array(const nlohmann::json& j, const char* key, Fn&& fn) {
    auto it = j.find(key);
    if (it == j.end() || !it->is_array())
        return {};
    return *it
         | std::views::transform(std::forward<Fn>(fn))
         | std::ranges::to<std::vector<T>>();
}

template <typename Range, typename Fn>
inline nlohmann::json to_json_array(Range&& range, Fn&& fn) {
    auto arr = nlohmann::json::array();
    for (auto&& item : range)
        arr.push_back(fn(item));
    return arr;
}

inline std::string read_c_str(const char* s) {
    return s ? std::string(s) : std::string{};
}

inline std::vector<std::string> read_c_string_array(const char* const* arr, uint32_t count) {
    if (!arr || count == 0)
        return {};
    return std::span<const char* const>(arr, count)
         | std::views::transform([](const char* s) { return read_c_str(s); })
         | std::ranges::to<std::vector<std::string>>();
}

class FlatBufferWriter {
public:
    explicit FlatBufferWriter(void* buffer)
        : base_(static_cast<std::byte*>(buffer)) {}

    size_t offset() const { return offset_; }

    template <typename T>
    T* alloc(size_t count = 1) {
        if (count == 0)
            return nullptr;
        offset_ = align_up(offset_, alignof(T));
        auto* ptr = reinterpret_cast<T*>(base_ + offset_);
        std::memset(ptr, 0, count * sizeof(T));
        offset_ += count * sizeof(T);
        return ptr;
    }

    const char* write_c_str(std::string_view s) {
        if (s.empty())
            return nullptr;
        auto* dst = reinterpret_cast<char*>(base_ + offset_);
        std::memcpy(dst, s.data(), s.size());
        dst[s.size()] = '\0';
        offset_ += s.size() + 1;
        return dst;
    }

    const char** write_string_array(const std::vector<std::string>& strings) {
        auto** arr = alloc<const char*>(strings.size());
        if (!arr)
            return nullptr;
        for (size_t i = 0; i < strings.size(); ++i)
            arr[i] = write_c_str(strings[i]);
        return arr;
    }

private:
    std::byte* base_;
    size_t     offset_ = 0;
};

}  // namespace rs::detail

// =================================================================
// Transform / Skeleton - JSON serialization (global scope: C types)
// =================================================================

inline void to_json(nlohmann::json& j, const Transform& t) {
    j = {{"x",  t.x },
         {"y",  t.y },
         {"z",  t.z },
         {"rx", t.rx},
         {"ry", t.ry},
         {"rz", t.rz},
         {"rw", t.rw}};
}

inline void from_json(const nlohmann::json& j, Transform& t) {
    t.x  = j.value("x", 0.0f);
    t.y  = j.value("y", 0.0f);
    t.z  = j.value("z", 0.0f);
    t.rx = j.value("rx", 0.0f);
    t.ry = j.value("ry", 0.0f);
    t.rz = j.value("rz", 0.0f);
    t.rw = j.value("rw", 1.0f);
}

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(SkeletonJointDesc, id, parentId, transform)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(SkeletonJointPose, id, transform)

// ============================================================
// C++ data models - namespace rs
// ============================================================

namespace rs {

// ============================================================
// stream_description - C++ model for StreamDescription
// ============================================================

struct stream_description {
    uint64_t           handle       = 0;
    std::string        channel;
    uint64_t           mapping_id   = 0;
    int32_t            viewpoint    = 0;
    std::string        name;
    uint32_t           width        = 0;
    uint32_t           height       = 0;
    RSPixelFormat      format       = RS_FMT_BGRA8;
    ProjectionClipping clipping     = {0.0f, 1.0f, 0.0f, 1.0f};
    std::string        mapping_name;
    int32_t            fragment     = 0;

    size_t bytes() const {
        size_t n = 0;
        detail::measure_c_strs(n, channel, name, mapping_name);
        return n;
    }

    size_t to_c(StreamDescription* dst, char* str_pool) const {
        dst->handle     = handle;
        dst->mappingId  = mapping_id;
        dst->iViewpoint = viewpoint;
        dst->width      = width;
        dst->height     = height;
        dst->format     = format;
        dst->clipping   = clipping;
        dst->iFragment  = fragment;

        detail::FlatBufferWriter writer(str_pool);
        dst->channel     = writer.write_c_str(channel);
        dst->name        = writer.write_c_str(name);
        dst->mappingName = writer.write_c_str(mapping_name);
        return writer.offset();
    }
};

inline void to_json(nlohmann::json& j, const stream_description& s) {
    j = {
        {"handle",      s.handle},
        {"channel",     s.channel},
        {"mappingId",   s.mapping_id},
        {"viewpoint",   s.viewpoint},
        {"name",        s.name},
        {"width",       s.width},
        {"height",      s.height},
        {"format",      std::to_underlying(s.format)},
        {"clipping",    s.clipping},
        {"mappingName", s.mapping_name},
        {"fragment",    s.fragment},
    };
}

inline void from_json(const nlohmann::json& j, stream_description& s) {
    s.handle       = j.value("handle",      0ull);
    s.channel      = j.value("channel",     "");
    s.mapping_id   = j.value("mappingId",   0ull);
    s.viewpoint    = j.value("viewpoint",   0);
    s.name         = j.value("name",        "");
    s.width        = j.value("width",       0u);
    s.height       = j.value("height",      0u);
    s.mapping_name = j.value("mappingName", "");
    s.fragment     = j.value("fragment",    0);
    s.format       = static_cast<RSPixelFormat>(j.value("format", 1u));
    if (j.contains("clipping"))
        from_json(j["clipping"], s.clipping);
}

// ============================================================
// Schema types
// ============================================================

enum class param_type : uint32_t {
    number    = 0,  // RS_PARAMETER_NUMBER
    image     = 1,  // RS_PARAMETER_IMAGE
    pose      = 2,  // RS_PARAMETER_POSE
    transform = 3,  // RS_PARAMETER_TRANSFORM
    text      = 4,  // RS_PARAMETER_TEXT
    event     = 5,  // RS_PARAMETER_EVENT
    skeleton  = 6,  // RS_PARAMETER_SKELETON
    array     = 7,  // RS_PARAMETER_ARRAY
};

enum class dmx_type : uint32_t {
    default_dmx = 0,  // RS_DMX_DEFAULT
    dmx8        = 1,  // RS_DMX_8
    dmx16_be    = 2,  // RS_DMX_16_BE
};

struct number_defaults {
    float min           = 0.0f;
    float max           = 1.0f;
    float step          = 0.1f;
    float default_value = 0.0f;
};

struct text_defaults {
    std::string default_value;
};

using param_defaults = std::variant<std::monostate, number_defaults, text_defaults>;

struct remote_parameter {
    std::string              group;
    std::string              display_name;
    std::string              key;
    param_type               type       = param_type::number;
    param_defaults           defaults;
    std::vector<std::string> options;
    int32_t                  dmx_offset = -1;
    dmx_type                 dmx        = dmx_type::default_dmx;
    uint32_t                 flags      = 0;
    uint32_t                 n_elements = 1;
};

struct scene {
    std::string                   name;
    std::vector<remote_parameter> parameters;
    uint64_t                      hash = 0;
};

struct schema {
    std::string              engine_name;
    std::string              engine_version;
    std::string              plugin_version;
    std::string              info;
    ::RSColourSpace          working_colour_space = RS_COLOUR_SPACE_UNKNOWN;
    std::vector<std::string> channels;
    std::vector<scene>       scenes;
    int32_t                  default_scene_index = -1;

    size_t bytes() const;
    ::Schema* to_c(void* buffer, size_t buffer_size) const;
    static schema from_c(const ::Schema* s);
};

// ============================================================
// Schema JSON serialization
// ============================================================

inline void to_json(nlohmann::json& j, const number_defaults& nd) {
    j = {
        {"min",          nd.min},
        {"max",          nd.max},
        {"step",         nd.step},
        {"defaultValue", nd.default_value},
    };
}

inline void from_json(const nlohmann::json& j, number_defaults& nd) {
    nd.min           = j.value("min",          0.0f);
    nd.max           = j.value("max",          1.0f);
    nd.step          = j.value("step",         0.1f);
    nd.default_value = j.value("defaultValue", 0.0f);
}

inline void to_json(nlohmann::json& j, const text_defaults& td) {
    j = {{"defaultValue", td.default_value}};
}

inline void from_json(const nlohmann::json& j, text_defaults& td) {
    td.default_value = j.value("defaultValue", "");
}

inline void to_json(nlohmann::json& j, const remote_parameter& p) {
    j["group"]       = p.group;
    j["displayName"] = p.display_name;
    j["key"]         = p.key;
    j["type"]        = std::to_underlying(p.type);

    if (p.type == param_type::number || p.type == param_type::event) {
        if (auto* nd = std::get_if<number_defaults>(&p.defaults)) {
            j["min"]          = nd->min;
            j["max"]          = nd->max;
            j["step"]         = nd->step;
            j["defaultValue"] = nd->default_value;
        } else {
            j["min"] = 0.0f; j["max"] = 1.0f; j["step"] = 0.1f; j["defaultValue"] = 0.0f;
        }
    } else if (p.type == param_type::text) {
        if (auto* td = std::get_if<text_defaults>(&p.defaults))
            j["defaultValue"] = td->default_value;
        else
            j["defaultValue"] = "";
    }

    j["options"]   = p.options;
    j["dmxOffset"] = p.dmx_offset;
    j["dmxType"]   = std::to_underlying(p.dmx);
    j["flags"]     = p.flags;
    j["nElements"] = p.n_elements;
}

inline void from_json(const nlohmann::json& j, remote_parameter& p) {
    p.group        = j.value("group",       "");
    p.display_name = j.value("displayName", "");
    p.key          = j.value("key",         "");
    auto raw_type  = j.value("type",        0u);
    p.type         = (raw_type <= std::to_underlying(param_type::array))
        ? static_cast<param_type>(raw_type) : param_type::number;

    switch (p.type) {
    case param_type::number:
    case param_type::event:
        p.defaults = number_defaults{
            j.value("min",          0.0f),
            j.value("max",          1.0f),
            j.value("step",         0.1f),
            j.value("defaultValue", 0.0f),
        };
        break;
    case param_type::text:
        p.defaults = text_defaults{.default_value = j.value("defaultValue", "")};
        break;
    default:
        p.defaults = std::monostate{};
        break;
    }

    p.options = detail::read_json_array<std::string>(j, "options");
    p.dmx_offset = j.value("dmxOffset", -1);
    auto raw_dmx = j.value("dmxType", 0u);
    p.dmx        = (raw_dmx <= std::to_underlying(dmx_type::dmx16_be))
        ? static_cast<dmx_type>(raw_dmx) : dmx_type::default_dmx;
    p.flags      = j.value("flags", 0u);
    p.n_elements = j.value("nElements", 1u);
}

inline void to_json(nlohmann::json& j, const scene& s) {
    j["name"] = s.name;
    j["hash"] = s.hash ? s.hash : std::hash<std::string>{}(s.name.empty() ? "" : s.name);
    j["parameters"] = s.parameters;
}

inline void from_json(const nlohmann::json& j, scene& s) {
    s.name = j.value("name", "");
    s.hash = j.value("hash", 0ull);
    s.parameters = detail::read_json_array<remote_parameter>(j, "parameters");
}

inline void to_json(nlohmann::json& j, const schema& s) {
    j["engineName"]    = s.engine_name;
    j["engineVersion"] = s.engine_version;
    j["pluginVersion"] = s.plugin_version;
    j["info"]          = s.info;
    j["workingColourSpace"] = std::to_underlying(s.working_colour_space);
    j["channels"]      = s.channels;
    j["scenes"]        = s.scenes;
    j["defaultSceneIndex"] = s.default_scene_index;
}

inline void from_json(const nlohmann::json& j, schema& s) {
    s.engine_name    = j.value("engineName",    "");
    s.engine_version = j.value("engineVersion", "");
    s.plugin_version = j.value("pluginVersion", "");
    s.info           = j.value("info",          "");
    auto raw_colour_space = j.value("workingColourSpace", 0u);
    constexpr auto kMaxColourSpace = static_cast<uint32_t>(std::to_underlying(RS_COLOUR_SPACE_P3DCI));
    s.working_colour_space = (raw_colour_space <= kMaxColourSpace)
        ? static_cast<::RSColourSpace>(raw_colour_space) : RS_COLOUR_SPACE_UNKNOWN;
    s.default_scene_index = j.value("defaultSceneIndex", -1);
    s.channels = detail::read_json_array<std::string>(j, "channels");
    s.scenes   = detail::read_json_array<scene>(j, "scenes");
}

// ============================================================
// Flat C buffer conversion
// ============================================================

inline size_t schema::bytes() const {
    size_t off = 0;
    detail::reserve_array<::Schema>(off, 1);
    detail::measure_c_strs(off, engine_name, engine_version, plugin_version, info);
    detail::reserve_string_array(off, channels);

    detail::reserve_array<::RemoteParameters>(off, scenes.size());
    for (const auto& sc : scenes) {
        detail::measure_c_str(off, sc.name);
        detail::reserve_array<::RemoteParameter>(off, sc.parameters.size());
        for (const auto& p : sc.parameters) {
            detail::measure_c_strs(off, p.group, p.display_name, p.key);
            if (p.type == param_type::text) {
                if (auto* td = std::get_if<text_defaults>(&p.defaults))
                    detail::measure_c_str(off, td->default_value);
            }
            detail::reserve_string_array(off, p.options);
        }
    }
    return off;
}

inline ::Schema* schema::to_c(void* buffer, size_t buffer_size) const {
    if (!buffer || buffer_size < bytes())
        return nullptr;

    detail::FlatBufferWriter writer(buffer);
    auto* s = writer.alloc<::Schema>();
    s->engineName    = writer.write_c_str(engine_name);
    s->engineVersion = writer.write_c_str(engine_version);
    s->pluginVersion = writer.write_c_str(plugin_version);
    s->info          = writer.write_c_str(info);
    s->workingColourSpace = working_colour_space;
    s->defaultSceneIndex = default_scene_index;

    s->channels.nChannels = static_cast<uint32_t>(channels.size());
    s->channels.channels = writer.write_string_array(channels);

    s->scenes.nScenes = static_cast<uint32_t>(scenes.size());
    s->scenes.scenes = writer.alloc<::RemoteParameters>(scenes.size());
    for (size_t i = 0; i < scenes.size(); ++i) {
        const auto& cpp_sc = scenes[i];
        auto& c_sc = s->scenes.scenes[i];
        c_sc.name = writer.write_c_str(cpp_sc.name);
        c_sc.hash = cpp_sc.hash;
        c_sc.nParameters = static_cast<uint32_t>(cpp_sc.parameters.size());
        c_sc.parameters = writer.alloc<::RemoteParameter>(cpp_sc.parameters.size());

        for (size_t k = 0; k < cpp_sc.parameters.size(); ++k) {
            const auto& cpp_p = cpp_sc.parameters[k];
            auto& c_p = c_sc.parameters[k];
            c_p.group       = writer.write_c_str(cpp_p.group);
            c_p.displayName = writer.write_c_str(cpp_p.display_name);
            c_p.key         = writer.write_c_str(cpp_p.key);
            c_p.type = static_cast<::RemoteParameterType>(std::to_underlying(cpp_p.type));

            if (cpp_p.type == param_type::number || cpp_p.type == param_type::event) {
                if (auto* nd = std::get_if<number_defaults>(&cpp_p.defaults)) {
                    c_p.defaults.number.min          = nd->min;
                    c_p.defaults.number.max          = nd->max;
                    c_p.defaults.number.step         = nd->step;
                    c_p.defaults.number.defaultValue = nd->default_value;
                }
            } else if (cpp_p.type == param_type::text) {
                if (auto* td = std::get_if<text_defaults>(&cpp_p.defaults))
                    c_p.defaults.text.defaultValue = writer.write_c_str(td->default_value);
            }

            c_p.nOptions = static_cast<uint32_t>(cpp_p.options.size());
            c_p.options  = writer.write_string_array(cpp_p.options);
            c_p.dmxOffset = cpp_p.dmx_offset;
            c_p.dmxType   = static_cast<::RemoteParameterDmxType>(std::to_underlying(cpp_p.dmx));
            c_p.flags     = cpp_p.flags;
            c_p.nElements = cpp_p.n_elements;
        }
    }

    return s;
}

inline schema schema::from_c(const ::Schema* s) {
    schema result;
    if (!s)
        return result;

    result.engine_name    = detail::read_c_str(s->engineName);
    result.engine_version = detail::read_c_str(s->engineVersion);
    result.plugin_version = detail::read_c_str(s->pluginVersion);
    result.info           = detail::read_c_str(s->info);
    result.working_colour_space = s->workingColourSpace;
    result.default_scene_index = s->defaultSceneIndex;
    result.channels = detail::read_c_string_array(s->channels.channels, s->channels.nChannels);

    if (!s->scenes.scenes)
        return result;

    for (uint32_t i = 0; i < s->scenes.nScenes; ++i) {
        const auto& c_sc = s->scenes.scenes[i];
        scene sc;
        sc.name = detail::read_c_str(c_sc.name);
        sc.hash = c_sc.hash;
        if (c_sc.parameters) {
            sc.parameters.reserve(c_sc.nParameters);
            for (uint32_t k = 0; k < c_sc.nParameters; ++k) {
                const auto& c_p = c_sc.parameters[k];
                remote_parameter p;
                p.group        = detail::read_c_str(c_p.group);
                p.display_name = detail::read_c_str(c_p.displayName);
                p.key          = detail::read_c_str(c_p.key);
                const auto raw_type = static_cast<uint32_t>(std::to_underlying(c_p.type));
                p.type = (raw_type <= std::to_underlying(param_type::array))
                    ? static_cast<param_type>(raw_type) : param_type::number;

                switch (c_p.type) {
                case RS_PARAMETER_NUMBER:
                case RS_PARAMETER_EVENT:
                    p.defaults = number_defaults{
                        .min           = c_p.defaults.number.min,
                        .max           = c_p.defaults.number.max,
                        .step          = c_p.defaults.number.step,
                        .default_value = c_p.defaults.number.defaultValue,
                    };
                    break;
                case RS_PARAMETER_TEXT:
                    p.defaults = text_defaults{
                        .default_value = detail::read_c_str(c_p.defaults.text.defaultValue),
                    };
                    break;
                default:
                    p.defaults = std::monostate{};
                    break;
                }

                p.options = detail::read_c_string_array(c_p.options, c_p.nOptions);
                p.dmx_offset = c_p.dmxOffset;
                const auto raw_dmx = static_cast<uint32_t>(std::to_underlying(c_p.dmxType));
                p.dmx = (raw_dmx <= std::to_underlying(dmx_type::dmx16_be))
                    ? static_cast<dmx_type>(raw_dmx) : dmx_type::default_dmx;
                p.flags = c_p.flags;
                p.n_elements = c_p.nElements;
                sc.parameters.push_back(std::move(p));
            }
        }
        result.scenes.push_back(std::move(sc));
    }
    return result;
}

// ============================================================
// Shared schema file I/O
// ============================================================

// Derive schema JSON path from project/asset path.
// e.g. "E:/Proj/MyProject.uproject" -> "E:/Proj/rs_myproject.json"
inline std::string schema_path(const std::filesystem::path& project_path) {
    std::string dir = project_path.parent_path().string();
    if (dir.empty())
        dir = ".";
    std::string stem = project_path.stem().string();
    std::ranges::transform(stem, stem.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return dir + "/rs_" + stem + ".json";
}

// Load schema from JSON file. Returns nullopt on failure.
inline std::optional<schema> load_schema_file(const std::filesystem::path& json_path) {
    std::ifstream f(json_path);
    if (!f)
        return std::nullopt;

    auto j = nlohmann::json::parse(f, nullptr, false);
    if (j.is_discarded())
        return std::nullopt;

    try {
        return j.get<schema>();
    } catch (...) {
        return std::nullopt;
    }
}

// Save schema to JSON file. Returns true on success.
inline bool save_schema_file(const std::filesystem::path& json_path, const schema& s) {
    try {
        std::ofstream out(json_path);
        if (!out)
            return false;
        out << nlohmann::json(s).dump(2);
        return static_cast<bool>(out);
    } catch (...) {
        return false;
    }
}

// ============================================================
// Skeleton C++ types (rs namespace)
// ============================================================

struct skeleton_pose_data {
    uint64_t                       layout_id      = 0;
    uint32_t                       layout_version = 1;
    Transform                      root_transform = {};
    std::vector<SkeletonJointPose> joints;
};

struct skeleton_layout_data {
    uint32_t                       version = 1;
    std::vector<SkeletonJointDesc> joints;
};

inline void to_json(nlohmann::json& j, const skeleton_pose_data& sp) {
    j["layoutId"]       = sp.layout_id;
    j["layoutVersion"]  = sp.layout_version;
    j["rootTransform"]  = sp.root_transform;
    j["joints"]         = sp.joints;
}

inline void from_json(const nlohmann::json& j, skeleton_pose_data& sp) {
    sp.layout_id      = j.value("layoutId", 0ull);
    sp.layout_version = j.value("layoutVersion", 1u);
    sp.root_transform = {};
    if (auto it = j.find("rootTransform"); it != j.end())
        from_json(*it, sp.root_transform);
    sp.joints = detail::read_json_array<SkeletonJointPose>(j, "joints");
}

inline void to_json(nlohmann::json& j, const skeleton_layout_data& sl) {
    j["version"] = sl.version;
    j["joints"]  = sl.joints;
}

inline void from_json(const nlohmann::json& j, skeleton_layout_data& sl) {
    sl.version = j.value("version", 1u);
    sl.joints = detail::read_json_array<SkeletonJointDesc>(j, "joints");
}

// ============================================================
// Per-frame protocol - Request
// ============================================================

struct Request {
    // Frame timeline time in seconds (from tick source start), not wall-clock time.
    double                          t            = 0.0;
    uint32_t                        scene        = 0;
    uint32_t                        flags        = 0;
    uint64_t                        schema_hash  = 0;
    std::vector<CameraData>         cameras;
    std::vector<float>              param_values;
    std::vector<std::string>        text_values;
    std::vector<ImageFrameData>     image_refs;
    skeleton_layout_data            skel_layout;
    std::vector<std::string>        joint_names;
    std::vector<skeleton_pose_data> skel_poses;
};

inline void to_json(nlohmann::json& j, const Request& r) {
    j["t"]          = r.t;
    j["scene"]      = r.scene;
    j["flags"]      = r.flags;
    j["schemaHash"] = r.schema_hash;
    j["cameras"]    = r.cameras;
    if (!r.param_values.empty())
        j["params"] = r.param_values;
    if (!r.text_values.empty())
        j["texts"]  = r.text_values;
    if (!r.image_refs.empty()) {
        j["images"] = detail::to_json_array(r.image_refs, [](const ImageFrameData& im) {
            return nlohmann::json{
                {"imageId", im.imageId},
                {"width",   im.width},
                {"height",  im.height},
                {"format",  std::to_underlying(im.format)},
            };
        });
    }
    if (!r.joint_names.empty()) {
        j["jointNames"]     = r.joint_names;
        j["skeletonLayout"] = r.skel_layout;
    }
    if (!r.skel_poses.empty())
        j["skeletonPoses"] = r.skel_poses;
}

inline void from_json(const nlohmann::json& j, Request& r) {
    r.t           = j.value("t",          0.0);
    r.scene       = j.value("scene",      0u);
    r.flags       = j.value("flags",      0u);
    r.schema_hash = j.value("schemaHash", 0ull);

    r.cameras         = detail::read_json_array<CameraData>(j, "cameras");
    r.param_values    = detail::read_json_array<float>(j, "params");
    r.text_values     = detail::read_json_array<std::string>(j, "texts");
    r.image_refs      = detail::read_json_array<ImageFrameData>(j, "images",
        [](const nlohmann::json& im) {
            ImageFrameData ifd = {};
            ifd.imageId = im.value("imageId", int64_t{0});
            ifd.width   = im.value("width",   0u);
            ifd.height  = im.value("height",  0u);
            ifd.format  = static_cast<RSPixelFormat>(im.value("format", 0u));
            return ifd;
        });

    r.skel_layout = skeleton_layout_data{};
    r.joint_names.clear();
    if (auto it = j.find("jointNames"); it != j.end() && it->is_array()) {
        r.joint_names = it->get<std::vector<std::string>>();
        r.skel_layout = j.value("skeletonLayout", skeleton_layout_data{});
    }
    r.skel_poses = detail::read_json_array<skeleton_pose_data>(j, "skeletonPoses");
}

// ============================================================
// Streams named pipe (rs-agent -> rs-dll)
// ============================================================

inline constexpr wchar_t kStreamsPipeName[] = L"\\\\.\\pipe\\rs_streams";

// ============================================================
// Discovery protocol - Announcement
// ============================================================

inline constexpr std::chrono::milliseconds kAnnouncementInterval{100};
inline constexpr uint16_t kDiscoveryPort       = 9580;
inline constexpr uint16_t kDefaultNodePort     = 9580;
inline constexpr uint16_t kTickPort            = 9581;
inline constexpr int      kAnnouncementVersion = 1;

struct Announcement {
    int                      version = kAnnouncementVersion;
    std::string              name;
    std::string              ip;
    uint16_t                 port = kDefaultNodePort;
    std::vector<std::string> apis;
};

inline void to_json(nlohmann::json& j, const Announcement& a) {
    j = {
        {"ver",  a.version},
        {"name", a.name},
        {"ip",   a.ip},
        {"port", a.port},
        {"apis", a.apis},
    };
}

inline void from_json(const nlohmann::json& j, Announcement& a) {
    a.version = j.value("ver", kAnnouncementVersion);
    a.name    = j.value("name", std::string{});
    a.ip      = j.value("ip", std::string{});

    const int port = j.value("port", static_cast<int>(kDefaultNodePort));
    if (port > 0 && port <= 65535)
        a.port = static_cast<uint16_t>(port);
    else
        a.port = kDefaultNodePort;

    a.apis.clear();
    if (auto it = j.find("apis"); it != j.end() && it->is_array()) {
        for (const auto& entry : *it) {
            if (entry.is_string())
                a.apis.push_back(entry.get<std::string>());
        }
    }
}

// ============================================================
// REST protocol - paths and data models
// ============================================================

namespace http {

inline constexpr std::string_view kHealthPath = "/api/health";
inline constexpr std::string_view kNodeInfoPath = "/api/node/info";
inline constexpr std::string_view kUnrealListPath = "/api/unreal/list";
inline constexpr std::string_view kUnrealStatusPath = "/api/unreal/status";
inline constexpr std::string_view kUnrealKillPath = "/api/unreal/kill";
inline constexpr std::string_view kRenderStreamSchemaPath = "/api/renderstream/schema";
inline constexpr std::string_view kRenderStreamLaunchPath = "/api/renderstream/launch";

struct HealthResponse {
    std::string status;
};

inline void to_json(nlohmann::json& j, const HealthResponse& r) {
    j = {{"status", r.status}};
}

inline void from_json(const nlohmann::json& j, HealthResponse& r) {
    r.status = j.value("status", std::string{});
}

struct VirtualScreen {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
};

inline void to_json(nlohmann::json& j, const VirtualScreen& s) {
    j = {
        {"x", s.x},
        {"y", s.y},
        {"w", s.w},
        {"h", s.h},
    };
}

inline void from_json(const nlohmann::json& j, VirtualScreen& s) {
    s.x = j.value("x", 0);
    s.y = j.value("y", 0);
    s.w = j.value("w", 0);
    s.h = j.value("h", 0);
}

struct DisplayInfo {
    int         index   = 0;
    int         x       = 0;
    int         y       = 0;
    int         w       = 0;
    int         h       = 0;
    bool        primary = false;
    std::string name;
};

inline void to_json(nlohmann::json& j, const DisplayInfo& d) {
    j = {
        {"index",   d.index},
        {"x",       d.x},
        {"y",       d.y},
        {"w",       d.w},
        {"h",       d.h},
        {"primary", d.primary},
        {"name",    d.name},
    };
}

inline void from_json(const nlohmann::json& j, DisplayInfo& d) {
    d.index   = j.value("index", 0);
    d.x       = j.value("x", 0);
    d.y       = j.value("y", 0);
    d.w       = j.value("w", 0);
    d.h       = j.value("h", 0);
    d.primary = j.value("primary", false);
    d.name    = j.value("name", std::string{});
}

struct NodeInfo {
    std::string              hostname;
    VirtualScreen            virtual_screen;
    std::vector<DisplayInfo> displays;
};

inline void to_json(nlohmann::json& j, const NodeInfo& n) {
    j = {
        {"hostname",       n.hostname},
        {"virtual_screen", n.virtual_screen},
        {"displays",       n.displays},
    };
}

inline void from_json(const nlohmann::json& j, NodeInfo& n) {
    n.hostname = j.value("hostname", std::string{});
    if (auto it = j.find("virtual_screen"); it != j.end() && it->is_object())
        from_json(*it, n.virtual_screen);
    else
        n.virtual_screen = {};
    n.displays = rs::detail::read_json_array<DisplayInfo>(j, "displays");
}

struct ProcessInfo {
    int pid = 0;
};

inline void to_json(nlohmann::json& j, const ProcessInfo& p) {
    j = {{"pid", p.pid}};
}

inline void from_json(const nlohmann::json& j, ProcessInfo& p) {
    p.pid = j.value("pid", 0);
}

struct SessionStatus {
    std::string       state = "idle";
    int               pid = 0;
    int64_t           launched_at = 0;
    int64_t           pipe_connected_at = 0;
    std::optional<int> exit_code;
    int64_t           exited_at = 0;
};

inline void to_json(nlohmann::json& j, const SessionStatus& s) {
    j = {
        {"state",             s.state},
        {"pid",               s.pid},
        {"launched_at",       s.launched_at},
        {"pipe_connected_at", s.pipe_connected_at},
        {"exit_code",         s.exit_code ? nlohmann::json(*s.exit_code) : nlohmann::json(nullptr)},
        {"exited_at",         s.exited_at},
    };
}

inline void from_json(const nlohmann::json& j, SessionStatus& s) {
    s.state             = j.value("state", "idle");
    s.pid               = j.value("pid", 0);
    s.launched_at       = j.value("launched_at", int64_t{0});
    s.pipe_connected_at = j.value("pipe_connected_at", int64_t{0});
    s.exited_at         = j.value("exited_at", int64_t{0});
    s.exit_code.reset();
    if (auto it = j.find("exit_code"); it != j.end() && !it->is_null() && it->is_number_integer())
        s.exit_code = it->get<int>();
}

struct KillRequest {
    int pid = 0;
};

inline void to_json(nlohmann::json& j, const KillRequest& r) {
    j = {{"pid", r.pid}};
}

inline void from_json(const nlohmann::json& j, KillRequest& r) {
    r.pid = j.value("pid", 0);
}

struct KillResponse {
    bool success = false;
};

inline void to_json(nlohmann::json& j, const KillResponse& r) {
    j = {{"success", r.success}};
}

inline void from_json(const nlohmann::json& j, KillResponse& r) {
    r.success = j.value("success", false);
}

struct LaunchRequest {
    std::string     engine_exe;
    std::string     project;
    std::string     map;
    std::string     node_name;
    nlohmann::json  ndisplay;
    nlohmann::json  streams = nlohmann::json::array();
};

inline void to_json(nlohmann::json& j, const LaunchRequest& r) {
    j = {
        {"engine_exe", r.engine_exe},
        {"project",    r.project},
        {"map",        r.map},
        {"node_name",  r.node_name},
        {"streams",    r.streams},
    };
    if (!r.ndisplay.is_null())
        j["ndisplay"] = r.ndisplay;
}

inline void from_json(const nlohmann::json& j, LaunchRequest& r) {
    r.engine_exe = j.value("engine_exe", std::string{});
    r.project    = j.value("project", std::string{});
    r.map        = j.value("map", std::string{});
    r.node_name  = j.value("node_name", std::string{});
    r.ndisplay   = nullptr;
    if (auto it = j.find("ndisplay"); it != j.end())
        r.ndisplay = *it;
    r.streams = nlohmann::json::array();
    if (auto it = j.find("streams"); it != j.end())
        r.streams = *it;
}

struct LaunchResponse {
    int pid = 0;
};

inline void to_json(nlohmann::json& j, const LaunchResponse& r) {
    j = {{"pid", r.pid}};
}

inline void from_json(const nlohmann::json& j, LaunchResponse& r) {
    r.pid = j.value("pid", 0);
}

} // namespace http

}  // namespace rs
