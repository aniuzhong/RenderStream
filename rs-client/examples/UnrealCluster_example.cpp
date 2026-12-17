// UnrealCluster_example.cpp - initialize, inspect schemas, and start a 1-2 node cluster.
//
// Usage: UnrealCluster_example [project_path]

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <thread>

#include "UnrealCluster.h"

static constexpr const char* kDefaultEngineExe =
    "C:/Users/hido/Epic Games/UE_5.9/Engine/Binaries/Win64/UnrealEditor.exe";
static constexpr const char* kAlternateEngineExe =
    "D:/Epic Games/UE_5.9/Engine/Binaries/Win64/UnrealEditor.exe";
static constexpr const char* kDefaultProjectPath =
    R"(D:\Unreal Projects\nDisplay_Demo_59\nDisplay_Demo.uproject)";

static const char* EngineExeForHost(const char* host) {
    if (std::strcmp(host, "10.241.12.217") == 0)
        return kAlternateEngineExe;
    return kDefaultEngineExe;
}

static volatile std::sig_atomic_t g_interrupted = 0;

extern "C" void OnStopSignal(int) {
    g_interrupted = 1;
}

static void PrintSchema(const UProjectSchema& schema) {
    fprintf(stderr, "  schema channels=%u scenes=%u\n",
            schema.channel_count, schema.scene_count);
    for (uint32_t i = 0; i < schema.channel_count; ++i)
        fprintf(stderr, "    channel[%u]: %s\n", i, schema.channels[i]);
    for (uint32_t i = 0; i < schema.scene_count; ++i)
        fprintf(stderr, "    scene[%u]: %s\n", i, schema.scenes[i]);
}

int main(int argc, char* argv[]) {
    const char* project_path = argc > 1 ? argv[1] : kDefaultProjectPath;

    fprintf(stderr, "=== UnrealCluster example ===\n");
    fprintf(stderr, "project: %s\n", project_path);

    std::signal(SIGINT, OnStopSignal);
    std::signal(SIGTERM, OnStopSignal);

    UnrealCluster* cluster = unreal_cluster_create();
    if (!cluster) {
        fprintf(stderr, "failed to create UnrealCluster\n");
        return 1;
    }

    if (!unreal_cluster_initialize(cluster)) {
        fprintf(stderr, "Initialize failed: %s\n",
                unreal_cluster_last_error(cluster));
        unreal_cluster_destroy(cluster);
        return 1;
    }

    UnrealNode nodes[64];
    uint32_t count = 0;
    if (!unreal_cluster_get_nodes(cluster, nodes, 64, &count)) {
        fprintf(stderr, "GetNodes failed: %s\n",
                unreal_cluster_last_error(cluster));
        unreal_cluster_destroy(cluster);
        return 1;
    }

    fprintf(stderr, "Found %u node(s), project: %s\n", count, project_path);

    char launch_scenes[UNREAL_CLUSTER_MAX_NODES][UPROJECT_SCHEMA_NAME_MAX]{};
    const uint32_t launch_count =
        count > UNREAL_CLUSTER_MAX_NODES ? UNREAL_CLUSTER_MAX_NODES : count;

    for (uint32_t i = 0; i < count; ++i) {
        fprintf(stderr, "\n  %s\n", nodes[i].name);
        fprintf(stderr, "    host: %s\n", nodes[i].host);

        UProjectSchema schema;
        if (!unreal_cluster_get_schema(cluster, nodes[i].host, project_path, &schema)) {
            fprintf(stderr, "    schema failed: %s\n",
                    unreal_cluster_last_error(cluster));
            continue;
        }
        PrintSchema(schema);

        if (i < launch_count && schema.scene_count > 0) {
            std::snprintf(launch_scenes[i], sizeof(launch_scenes[i]), "%s",
                          schema.scenes[0]);
        }
    }

    if (launch_count == 0) {
        fprintf(stderr, "\nNo nodes available to start.\n");
        unreal_cluster_destroy(cluster);
        return 1;
    }

    UnrealClusterLaunchOptions options{};
    options.node_count = launch_count;
    for (uint32_t i = 0; i < launch_count; ++i) {
        auto& row = options.nodes[i];
        std::snprintf(row.host, sizeof(row.host), "%s", nodes[i].host);
        std::snprintf(row.engine_exe, sizeof(row.engine_exe), "%s",
                      EngineExeForHost(nodes[i].host));
        std::snprintf(row.project_path, sizeof(row.project_path), "%s", project_path);
        std::snprintf(row.scene, sizeof(row.scene), "%s", launch_scenes[i]);
        std::snprintf(row.channel, sizeof(row.channel), "%s",
                      i == 0 ? "camera0" : "camera1");
    }

    fprintf(stderr, "\nStarting cluster (%u node(s))...\n", launch_count);
    if (!unreal_cluster_start(cluster, &options)) {
        fprintf(stderr, "Start failed: %s\n",
                unreal_cluster_last_error(cluster));
        unreal_cluster_destroy(cluster);
        return 1;
    }

    fprintf(stderr, "Cluster started. Press Ctrl+C to stop local ticks.\n");
    while (!g_interrupted)
        std::this_thread::sleep_for(std::chrono::milliseconds(200));

    fprintf(stderr, "\nStopping local ticks...\n");
    unreal_cluster_destroy(cluster);
    fprintf(stderr, "Done. Remote UE processes are left running for curl kill.\n");
    return 0;
}
