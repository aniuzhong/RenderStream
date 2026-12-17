#pragma once

#include <stdint.h>

#if defined(_WIN32)
#  if defined(RENDER_STREAM_CLIENT_EXPORTS)
#    define UNREAL_CLUSTER_API __declspec(dllexport)
#  else
#    define UNREAL_CLUSTER_API __declspec(dllimport)
#  endif
#else
#  define UNREAL_CLUSTER_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct UnrealCluster UnrealCluster;

typedef struct {
    char name[256];
    char host[64];
} UnrealNode;

#define UPROJECT_SCHEMA_NAME_MAX      256
#define UPROJECT_SCHEMA_MAX_CHANNELS  32
#define UPROJECT_SCHEMA_MAX_SCENES    32

typedef struct {
    uint32_t channel_count;
    char     channels[UPROJECT_SCHEMA_MAX_CHANNELS][UPROJECT_SCHEMA_NAME_MAX];

    uint32_t scene_count;
    char     scenes[UPROJECT_SCHEMA_MAX_SCENES][UPROJECT_SCHEMA_NAME_MAX];
} UProjectSchema;

#define UNREAL_CLUSTER_MAX_NODES   2
#define UNREAL_CLUSTER_PATH_MAX    512

typedef struct {
    char host[64];
    char engine_exe[UNREAL_CLUSTER_PATH_MAX];
    char project_path[UNREAL_CLUSTER_PATH_MAX];
    char scene[UPROJECT_SCHEMA_NAME_MAX];
    char channel[UPROJECT_SCHEMA_NAME_MAX];
} UnrealClusterLaunchNode;

typedef struct {
    uint32_t node_count;
    UnrealClusterLaunchNode nodes[UNREAL_CLUSTER_MAX_NODES];
} UnrealClusterLaunchOptions;

UNREAL_CLUSTER_API UnrealCluster* unreal_cluster_create(void);
UNREAL_CLUSTER_API void unreal_cluster_destroy(UnrealCluster* c);
UNREAL_CLUSTER_API int unreal_cluster_initialize(UnrealCluster* c);

// Queries the current live node snapshot from rs::Finder on every call.
// - If out_nodes is NULL or capacity is 0, only writes the required count.
// - If capacity is too small, sets *out_count to the required count, writes
//   last_error and returns 0.
// - Otherwise copies up to capacity nodes into out_nodes and returns 1.
UNREAL_CLUSTER_API int unreal_cluster_get_nodes(UnrealCluster* c, UnrealNode* out_nodes,
                                                uint32_t capacity, uint32_t* out_count);

// Queries the project schema from the node matching host (UnrealNode.host).
// The result is copied into caller-owned out_schema; no schema is cached.
// Returns 0 with last_error set if the node is unavailable, the HTTP/schema
// request fails, or the schema exceeds the fixed capacity limits.
UNREAL_CLUSTER_API int unreal_cluster_get_schema(UnrealCluster* cluster, const char* host,
                                                 const char* project_path, UProjectSchema* out_schema);

// Starts one fixed nDisplay topology described by options.
// All rows are validated (node identity, schema, scene, channel) before any
// remote launch is attempted; the first error fails fast.
UNREAL_CLUSTER_API int unreal_cluster_start(
    UnrealCluster* cluster,
    const UnrealClusterLaunchOptions* options);

UNREAL_CLUSTER_API const char* unreal_cluster_last_error(const UnrealCluster* c);

#ifdef __cplusplus
}
#endif
