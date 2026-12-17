#include "UnrealCluster.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "internal/UnrealClusterImpl.h"

namespace {

template <size_t N>
void CopyString(char (&dst)[N], const std::string& src) {
    const size_t length = std::min(src.size(), N - 1);
    if (length > 0)
        std::memcpy(dst, src.data(), length);
    dst[length] = '\0';
}

} // namespace

struct UnrealCluster {
    UnrealClusterImpl impl;
    std::string       last_error;
};

extern "C" UNREAL_CLUSTER_API UnrealCluster* unreal_cluster_create(void) {
    try {
        return new UnrealCluster();
    } catch (...) {
        return nullptr;
    }
}

extern "C" UNREAL_CLUSTER_API void unreal_cluster_destroy(UnrealCluster* cluster) {
    delete cluster;
}

extern "C" UNREAL_CLUSTER_API int
unreal_cluster_initialize(UnrealCluster* cluster) {
    if (!cluster)
        return 0;

    auto result = cluster->impl.Initialize();
    if (!result) {
        cluster->last_error = result.error().message;
        return 0;
    }

    cluster->last_error.clear();
    return 1;
}

extern "C" UNREAL_CLUSTER_API int
unreal_cluster_get_nodes(UnrealCluster* cluster, UnrealNode* out_nodes,
                         uint32_t capacity, uint32_t* out_count) {
    if (out_count)
        *out_count = 0;
    if (!cluster || !out_count)
        return 0;

    auto result = cluster->impl.GetNodes();
    if (!result) {
        cluster->last_error = result.error().message;
        return 0;
    }

    const auto& nodes = *result;
    const uint32_t count = static_cast<uint32_t>(nodes.size());
    *out_count = count;

    if (!out_nodes || capacity == 0) {
        cluster->last_error.clear();
        return 1;
    }

    if (capacity < count) {
        cluster->last_error = "node buffer too small";
        return 0;
    }

    for (uint32_t i = 0; i < count; ++i) {
        CopyString(out_nodes[i].name, nodes[i].name);
        CopyString(out_nodes[i].host, nodes[i].host);
    }

    cluster->last_error.clear();
    return 1;
}

extern "C" UNREAL_CLUSTER_API int
unreal_cluster_get_schema(UnrealCluster* cluster, const char* host,
                          const char* project_path, UProjectSchema* out_schema) {
    if (out_schema)
        *out_schema = UProjectSchema{};
    if (!cluster)
        return 0;
    if (!out_schema || !host || !host[0] || !project_path || !project_path[0]) {
        cluster->last_error = "invalid argument";
        return 0;
    }

    auto result = cluster->impl.GetSchema(host, project_path);
    if (!result) {
        cluster->last_error = result.error().message;
        return 0;
    }

    const rs::schema& schema = *result;
    if (schema.channels.size() > UPROJECT_SCHEMA_MAX_CHANNELS) {
        cluster->last_error = "schema has too many channels";
        return 0;
    }
    if (schema.scenes.size() > UPROJECT_SCHEMA_MAX_SCENES) {
        cluster->last_error = "schema has too many scenes";
        return 0;
    }
    for (const auto& channel : schema.channels) {
        if (channel.size() >= UPROJECT_SCHEMA_NAME_MAX) {
            cluster->last_error = "schema channel name too long";
            return 0;
        }
    }
    for (const auto& scene : schema.scenes) {
        if (scene.name.size() >= UPROJECT_SCHEMA_NAME_MAX) {
            cluster->last_error = "schema scene name too long";
            return 0;
        }
    }

    UProjectSchema snapshot{};
    snapshot.channel_count = static_cast<uint32_t>(schema.channels.size());
    for (size_t i = 0; i < schema.channels.size(); ++i)
        CopyString(snapshot.channels[i], schema.channels[i]);

    snapshot.scene_count = static_cast<uint32_t>(schema.scenes.size());
    for (size_t i = 0; i < schema.scenes.size(); ++i)
        CopyString(snapshot.scenes[i], schema.scenes[i].name);
    *out_schema = snapshot;
    cluster->last_error.clear();
    return 1;
}

namespace {

bool ReadFixedString(const char* data, size_t capacity, std::string& out) {
    if (!data || !std::memchr(data, '\0', capacity))
        return false;
    out.assign(data);
    return true;
}

} // namespace

extern "C" UNREAL_CLUSTER_API int
unreal_cluster_start(
    UnrealCluster* cluster,
    const UnrealClusterLaunchOptions* options) {
    if (!cluster)
        return 0;
    if (!options) {
        cluster->last_error = "invalid launch options";
        return 0;
    }
    if (options->node_count == 0 ||
        options->node_count > UNREAL_CLUSTER_MAX_NODES) {
        cluster->last_error = "invalid launch node count";
        return 0;
    }

    UnrealClusterImpl::LaunchOptions launch_options;
    launch_options.nodes.reserve(options->node_count);
    for (uint32_t i = 0; i < options->node_count; ++i) {
        const auto& row = options->nodes[i];
        UnrealClusterImpl::LaunchNode node;
        if (!ReadFixedString(row.host, sizeof(row.host), node.host) ||
            !ReadFixedString(row.engine_exe, sizeof(row.engine_exe), node.engine_exe) ||
            !ReadFixedString(row.project_path, sizeof(row.project_path), node.project_path) ||
            !ReadFixedString(row.scene, sizeof(row.scene), node.scene) ||
            !ReadFixedString(row.channel, sizeof(row.channel), node.channel)) {
            cluster->last_error =
                "launch node[" + std::to_string(i) + "] string is not null-terminated";
            return 0;
        }
        launch_options.nodes.push_back(std::move(node));
    }

    auto result = cluster->impl.Start(launch_options);
    if (!result) {
        cluster->last_error = result.error().message;
        return 0;
    }

    cluster->last_error.clear();
    return 1;
}

extern "C" UNREAL_CLUSTER_API const char*
unreal_cluster_last_error(const UnrealCluster* cluster) {
    if (!cluster)
        return "invalid cluster";
    return cluster->last_error.c_str();
}
