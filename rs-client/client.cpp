#include "client.h"

#include "http.h"

#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>

// ============================================================
// Factory
// ============================================================

extern "C" RENDER_STREAM_CLIENT_API IRenderStreamClient* CreateRenderStreamClient() {
    return new RenderStreamClient();
}

extern "C" RENDER_STREAM_CLIENT_API void DestroyRenderStreamClient(IRenderStreamClient* p) {
    delete p;
}

// ============================================================
// Construction / Destruction
// ============================================================

RenderStreamClient::RenderStreamClient() {
}

RenderStreamClient::~RenderStreamClient() {
    Disconnect();
}

// ============================================================
// Default logging (convenience, not in interface)
// ============================================================

void RenderStreamClient::EnableDefaultLogging(const std::string& tag) {
    auto out = spdlog::get(tag);
    if (!out) {
        out = spdlog::stdout_color_mt(tag);
        out->set_pattern("[%n] %v");
        out->set_level(spdlog::level::info);
    }

    on_frame_ack_ = [out](const CameraResponseData& ack) {
        out->debug("t={:.3f} camera(id={} x={:.2f} y={:.2f} z={:.2f})",
            ack.tTracked, ack.camera.id, ack.camera.x, ack.camera.y, ack.camera.z);
    };

    on_status_ = [out](const std::string& text) {
        out->info("Status: {}", text);
    };

    on_log_ = [out](const std::string& text) {
        out->info("{}", text);
    };

    on_profiling_ = [out](const std::string& json) {
        auto j = nlohmann::json::parse(json);
        float frame_time = 0, gpu_time = 0, await_time = 0;
        for (const auto& e : j["entries"]) {
            std::string name = e.value("name", "");
            if (name == "Frame Time")      frame_time = e.value("value", 0.0f);
            else if (name == "GPU Time")   gpu_time  = e.value("value", 0.0f);
            else if (name == "Await Time") await_time = e.value("value", 0.0f);
        }
        float fps = frame_time > 0.0f ? 1000.0f / frame_time : 0.0f;
        out->debug("frame={:.1f}ms ({:.0f}fps) gpu={:.1f}ms await={:.1f}ms",
            frame_time, fps, gpu_time, await_time);
    };
}

// ============================================================
// Discovery
// ============================================================

int RenderStreamClient::Discover(int timeout_ms, RS_OnNodeDiscovered on_node, void* userdata) {
    if (!on_node || timeout_ms <= 0) return 0;

    if (auto started = finder_.Start(); !started) {
        if (on_log_)
            on_log_("discover start failed: " + started.error().message());
        return 0;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(timeout_ms));

    const auto nodes = finder_.Nodes();
    int reported = 0;
    for (const auto& node : nodes) {
        ++reported;
        int stop = on_node(node.name.c_str(), node.ip.c_str(),
                           static_cast<int>(node.port), userdata);
        if (stop != 0)
            break;
    }

    return reported;
}

// ============================================================
// Queries
// ============================================================

static bool ValidEndpoint(const char* host, int port) {
    return host && host[0] != '\0' && port > 0 && port <= 65535;
}

int RenderStreamClient::LoadNodeInfo(const char* host, int port, RS_OnNodeInfo on_info, void* userdata) {
    if (!on_info || !ValidEndpoint(host, port)) return 0;

    auto info = rs::http::GetNodeInfo(host, static_cast<uint16_t>(port));
    if (!info) return 0;

    const auto json = nlohmann::json(*info).dump();
    on_info(json.c_str(), userdata);
    return 1;
}

int RenderStreamClient::LoadSchema(const char* host, int port, const char* project_path,
                                     RS_OnSchemaLoaded on_schema, void* userdata) {
    if (!on_schema || !project_path || !ValidEndpoint(host, port)) return 0;

    auto result = rs::http::GetRenderStreamSchema(
        host, static_cast<uint16_t>(port), project_path);
    if (!result) {
        if (on_log_)
            on_log_("schema error: " + result.error().message);
        return 0;
    }

    try {
        schema_ = std::move(*result);
        if (schema_.scenes.empty()) {
            if (on_log_)
                on_log_("schema has no scenes: " + std::string(project_path));
            return 0;
        }

        // Build parameter name→offset map and fill defaults
        param_map_.clear();
        size_t offset = 0;
        if (!schema_.scenes.empty()) {
            for (const auto& p : schema_.scenes[0].parameters) {
                param_map_[p.key] = offset;
                switch (p.type) {
                case rs::param_type::pose:
                case rs::param_type::transform: offset += 16; break;
                case rs::param_type::number:
                case rs::param_type::event: offset += 1; break;
                case rs::param_type::array: offset += p.n_elements; break;
                default: break;
                }
            }
        }
        param_values_.resize(offset, 0.0f);
        // Fill defaults
        if (!schema_.scenes.empty()) {
            size_t i = 0;
            for (const auto& p : schema_.scenes[0].parameters) {
                switch (p.type) {
                case rs::param_type::number:
                case rs::param_type::event:
                    if (auto* nd = std::get_if<rs::number_defaults>(&p.defaults))
                        param_values_[i] = nd->default_value;
                    else
                        param_values_[i] = 0.0f;
                    ++i;
                    break;
                case rs::param_type::pose:
                case rs::param_type::transform:
                    for (int r = 0; r < 4; ++r)
                        for (int c = 0; c < 4; ++c)
                            param_values_[i++] = (r == c) ? 1.0f : 0.0f;
                    break;
                case rs::param_type::array:
                    i += p.n_elements;
                    break;
                default: break;
                }
            }
        }

        const auto json = nlohmann::json(schema_).dump();
        on_schema(json.c_str(), userdata);
        return 1;
    } catch (const std::exception& e) {
        if (on_log_)
            on_log_(std::string("schema parse error: ") + e.what());
        return 0;
    }
}

int RenderStreamClient::GetSessionStatus(const char* host, int port, RS_Status* out) {
    if (!out || !ValidEndpoint(host, port)) return 0;

    auto result = rs::http::GetUnrealStatus(host, static_cast<uint16_t>(port));
    if (!result) return 0;

    const auto& status = *result;
    out->pid               = status.pid;
    out->exit_code         = status.exit_code.value_or(-1);
    out->launched_at       = status.launched_at;
    out->pipe_connected_at = status.pipe_connected_at;

    if (status.state == "launching")      out->state = 1;
    else if (status.state == "running")   out->state = 2;
    else                                  out->state = 0;

    return 1;
}

// ============================================================
// Session
// ============================================================

int RenderStreamClient::LaunchUnrealEditor(const char* host, int port, const char* config_json) {
    if (!config_json || !ValidEndpoint(host, port)) return 0;

    rs::http::LaunchRequest request;
    try {
        request = nlohmann::json::parse(config_json).get<rs::http::LaunchRequest>();
    } catch (...) {
        return 0;
    }

    auto result = rs::http::LaunchRenderStream(
        host, static_cast<uint16_t>(port), request);
    if (!result) return 0;
    return result->pid;
}

int RenderStreamClient::KillUnrealEditor(const char* host, int port, int pid) {
    if (!ValidEndpoint(host, port)) return 0;

    auto result = rs::http::KillUnreal(
        host, static_cast<uint16_t>(port), pid);
    if (!result) return 0;
    return result->success ? 1 : 0;
}

// ============================================================
// Frame data
// ============================================================


uint64_t RenderStreamClient::SchemaHash(int scene_index) const {
    if (scene_index < 0 || static_cast<size_t>(scene_index) >= schema_.scenes.size())
        return 0;
    return schema_.scenes[scene_index].hash;
}

uint64_t RenderStreamClient::SchemaHash() const {
    return SchemaHash(0);
}

void RenderStreamClient::SetCameras(const CameraData* cameras, uint32_t count) {
    cameras_.resize(count);
    if (count && cameras)
        memcpy(cameras_.data(), cameras, count * sizeof(CameraData));
}

void RenderStreamClient::SetParameters(const char* key, const float* values, uint32_t count) {
    auto it = param_map_.find(key);
    if (it == param_map_.end() || it->second + count > param_values_.size())
        return;
    memcpy(param_values_.data() + it->second, values, count * sizeof(float));
}

void RenderStreamClient::SetTexts(const char* const* values, uint32_t count) {
    text_values_.clear();
    for (uint32_t i = 0; i < count; ++i)
        text_values_.emplace_back(values[i] ? values[i] : "");
}

void RenderStreamClient::SetSkeleton(const SkeletonLayout* layout, uint32_t layout_joint_count,
                                      const char* const* joint_names,
                                      const SkeletonPose* pose, uint32_t pose_joint_count) {
    skel_layout_ = rs::skeleton_layout_data{};
    joint_names_.clear();
    skel_poses_.clear();

    if (!layout || !layout->joints)
        return;

    skel_layout_.version = 1;
    for (uint32_t i = 0; i < layout_joint_count; ++i) {
        const auto& cj = layout->joints[i];
        SkeletonJointDesc jd;
        jd.id        = cj.id;
        jd.parentId  = cj.parentId;
        jd.transform = cj.transform;
        skel_layout_.joints.push_back(jd);
    }

    for (uint32_t i = 0; i < layout_joint_count; ++i)
        joint_names_.emplace_back(joint_names && joint_names[i] ? joint_names[i] : "");

    if (pose && pose->joints) {
        rs::skeleton_pose_data sp;
        sp.layout_id      = pose->layoutId;
        sp.layout_version = pose->layoutVersion;
        sp.root_transform = pose->rootTransform;
        for (uint32_t i = 0; i < pose_joint_count; ++i)
            sp.joints.push_back(pose->joints[i]);
        skel_poses_.push_back(std::move(sp));
    }
}

void RenderStreamClient::SetSchemaHash(uint64_t hash) {
    schema_hash_ = hash;
}

void RenderStreamClient::SetFps(double fps) {
    fps_ = fps;
}

// ============================================================
// Callbacks
// ============================================================

void RenderStreamClient::SetFrameAckCallback(RS_OnFrameAck fn, void* ctx) {
    if (fn) on_frame_ack_ = [fn, ctx](const CameraResponseData& ack) { fn(&ack, ctx); };
    else    on_frame_ack_ = nullptr;
}
void RenderStreamClient::SetStatusCallback(RS_OnStatus fn, void* ctx) {
    if (fn) on_status_ = [fn, ctx](const std::string& text) { fn(text.c_str(), ctx); };
    else    on_status_ = nullptr;
}
void RenderStreamClient::SetLogCallback(RS_OnLog fn, void* ctx) {
    if (fn) on_log_ = [fn, ctx](const std::string& text) { fn(text.c_str(), ctx); };
    else    on_log_ = nullptr;
}
void RenderStreamClient::SetProfilingCallback(RS_OnProfiling fn, void* ctx) {
    if (fn) on_profiling_ = [fn, ctx](const std::string& json) { fn(json.c_str(), ctx); };
    else    on_profiling_ = nullptr;
}
void RenderStreamClient::SetBuildParamsCallback(RS_OnBuildParams fn, void* ctx) {
    if (fn) on_build_params_ = [fn, ctx](double t, std::vector<float>& vals) {
        fn(t, vals.data(), static_cast<uint32_t>(vals.size()), ctx);
    };
    else on_build_params_ = nullptr;
}
void RenderStreamClient::SetBuildTextsCallback(RS_OnBuildTexts fn, void* ctx) {
    if (fn) on_build_texts_ = [fn, ctx](double t, std::vector<std::string>& texts) {
        std::vector<std::string> bufs(texts.size());
        std::vector<char*> ptrs(texts.size());
        for (size_t i = 0; i < texts.size(); ++i) {
            bufs[i].assign(texts[i].begin(), texts[i].end());
            bufs[i].resize(256, '\0');
            ptrs[i] = bufs[i].data();
        }
        fn(t, ptrs.data(), static_cast<uint32_t>(ptrs.size()), ctx);
        for (size_t i = 0; i < texts.size(); ++i)
            texts[i] = ptrs[i];
    };
    else on_build_texts_ = nullptr;
}
void RenderStreamClient::SetBuildSkeletonCallback(RS_OnBuildSkeleton fn, void* ctx) {
    if (fn) on_build_skeleton_ = [fn, ctx](double t, std::vector<rs::skeleton_pose_data>& poses) {
        if (poses.empty()) return;
        auto& p = poses[0];
        SkeletonPose sp;
        sp.layoutId      = p.layout_id;
        sp.layoutVersion = p.layout_version;
        sp.rootTransform  = p.root_transform;
        sp.joints        = p.joints.data();
        fn(t, &sp, static_cast<uint32_t>(p.joints.size()), ctx);
        p.root_transform = sp.rootTransform;
    };
    else on_build_skeleton_ = nullptr;
}
void RenderStreamClient::SetBuildCamerasCallback(RS_OnBuildCameras fn, void* ctx) {
    if (fn) on_build_cameras_ = [fn, ctx](double t, std::vector<CameraData>& cams) {
        fn(t, cams.data(), static_cast<uint32_t>(cams.size()), ctx);
    };
    else on_build_cameras_ = nullptr;
}

// ============================================================
// Connection & Run
// ============================================================

int RenderStreamClient::GetState() {
    return state_.load();
}

int RenderStreamClient::Connect(const char* host, int retries, int tick_port) {
    if (!host || host[0] == '\0' || tick_port <= 0 || tick_port > 65535) {
        state_.store(Error);
        return 0;
    }

    state_.store(Connecting);

    if (driver_) {
        driver_->Stop();
        (void)driver_->Wait();
        driver_.reset();
    }

    rs::ClusterDriver::Options options;
    options.tick.fps = fps_;
    options.connect_retry_delay = std::chrono::seconds(1);

    std::vector<rs::ClusterDriver::Node> nodes;
    rs::ClusterDriver::Node node;
    node.id = "node0";
    node.host = host;
    node.tick_port = static_cast<uint16_t>(tick_port);
    node.connect_retries = retries;
    nodes.push_back(std::move(node));

    driver_ = std::make_unique<rs::ClusterDriver>(std::move(nodes), options);
    driver_->SetFrameBuilder(
        [this](const rs::TickFrame& frame, std::string_view, rs::Request& req) {
            BuildRequest(frame.t, req);
        });
    driver_->SetEventHandler(
        [this](std::string_view node_id, const rs::TickLink::Event& event) {
            HandleTickEvent(node_id, event);
        });

    auto result = driver_->Connect();
    if (!result) {
        state_.store(Error);
        if (on_log_) {
            on_log_("failed to connect after " + std::to_string(retries) +
                    " retries: " + result.error().message);
        }
        return 0;
    }

    state_.store(Running);
    if (on_log_)
        on_log_(std::string("connected to ") + host + ":" + std::to_string(tick_port));
    return 1;
}

void RenderStreamClient::Disconnect() {
    if (driver_) {
        driver_->Stop();
        (void)driver_->Wait();
    }
    running_.store(false);
    state_.store(Ready);
}

void RenderStreamClient::Start() {
    if (!driver_) {
        state_.store(Error);
        if (on_log_)
            on_log_("start failed: not connected");
        return;
    }

    running_.store(true);
    state_.store(Running);
    frame_seq_ = 0;

    if (on_log_)
        on_log_("loop started at " + std::to_string(fps_) + " fps");

    auto started = driver_->Start();
    if (!started) {
        running_.store(false);
        state_.store(Error);
        if (on_log_)
            on_log_("start failed: " + started.error().message);
        return;
    }

    auto result = driver_->Wait();
    running_.store(false);
    int final_state = Stopping;
    if (!result) {
        final_state = Error;
        if (on_log_)
            on_log_("loop error: " + result.error().message());
    } else if (*result == rs::ClusterDriver::StopReason::Error) {
        final_state = Error;
    }
    if (state_.load() != Ready)
        state_.store(final_state);

    if (on_log_)
        on_log_("loop ended (frames=" + std::to_string(frame_seq_) + ")");
}

void RenderStreamClient::Stop() {
    if (!running_.load())
        return;
    state_.store(Stopping);
    if (driver_)
        driver_->Stop();
}

void RenderStreamClient::HandleTickEvent(
    std::string_view /*node_id*/, const rs::TickLink::Event& event) {
    if (const auto* ack = std::get_if<rs::TickLink::FrameAckEvent>(&event)) {
        if (on_frame_ack_)
            on_frame_ack_(ack->ack);
    } else if (const auto* status = std::get_if<rs::TickLink::StatusEvent>(&event)) {
        if (on_status_)
            on_status_(status->text);
    } else if (const auto* profiling = std::get_if<rs::TickLink::ProfilingEvent>(&event)) {
        if (on_profiling_)
            on_profiling_(profiling->json);
    } else if (const auto* log = std::get_if<rs::TickLink::LogEvent>(&event)) {
        if (on_log_)
            on_log_(log->text);
    } else if (const auto* connection = std::get_if<rs::TickLink::ConnectionEvent>(&event)) {
        if (on_log_)
            on_log_(std::string("recv disconnected: ") + connection->error.message());
    }
}

void RenderStreamClient::BuildRequest(double t, rs::Request& req) {
    std::vector<CameraData> frame_cameras = cameras_;
    if (on_build_cameras_)
        on_build_cameras_(t, frame_cameras);

    for (size_t i = 0; i < frame_cameras.size(); ++i)
        frame_cameras[i].id = static_cast<uint64_t>(i + 1);

    if (on_build_params_)
        on_build_params_(t, param_values_);
    if (on_build_texts_)
        on_build_texts_(t, text_values_);
    if (on_build_skeleton_)
        on_build_skeleton_(t, skel_poses_);

    req.t            = t;
    req.scene        = 0;
    req.flags        = 0;
    req.schema_hash  = schema_hash_;
    req.cameras      = std::move(frame_cameras);
    req.param_values = param_values_;
    req.text_values  = text_values_;
    req.skel_layout  = skel_layout_;
    req.joint_names  = joint_names_;
    req.skel_poses   = skel_poses_;

    // Log first 3 frames of skeleton data for debugging
    if (frame_seq_ < 3 && !req.skel_poses.empty()) {
        const auto& p = req.skel_poses[0];
        fprintf(stderr, "  [skel_debug] frame=%d layout_id=%llu nJoints=%zu "
                "rootPos=(%.3f, %.3f, %.3f) nJointNames=%zu nLayoutJoints=%zu\n",
                frame_seq_, (unsigned long long)p.layout_id, p.joints.size(),
                p.root_transform.x, p.root_transform.y, p.root_transform.z,
                req.joint_names.size(), req.skel_layout.joints.size());
    }

    ++frame_seq_;
}

