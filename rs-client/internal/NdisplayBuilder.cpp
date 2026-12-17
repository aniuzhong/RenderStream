#include "NdisplayBuilder.h"

#include <algorithm>
#include <exception>
#include <string>
#include <utility>
#include <vector>

#include "ndisplay.hpp"

namespace {

constexpr int kDefaultWidth = 1920;
constexpr int kDefaultHeight = 1080;

std::string JoinErrors(const std::vector<std::string>& errors) {
    std::string message = "invalid nDisplay configuration";
    for (const auto& error : errors)
        message += ": " + error;
    return message;
}

} // namespace

std::expected<NdisplayPlan, std::string>
BuildNdisplayPlan(const std::vector<NdisplayTarget>& targets) {
    if (targets.empty() || targets.size() > 2)
        return std::unexpected(std::string("nDisplay plan requires 1 or 2 targets"));

    for (size_t i = 0; i < targets.size(); ++i) {
        if (targets[i].logical_name.empty() || targets[i].host.empty() ||
            targets[i].channel.empty()) {
            return std::unexpected(
                "nDisplay target[" + std::to_string(i) + "] has empty field");
        }
    }

    const bool shared_channel = std::all_of(
        targets.begin(), targets.end(),
        [&](const NdisplayTarget& target) {
            return target.channel == targets.front().channel;
        });

    ndisplay::Configuration cfg;
    cfg.description = "UnrealCluster";
    cfg.override_viewports_from_external_config = true;

    for (size_t i = 0; i < targets.size(); ++i) {
        const auto& target = targets[i];
        const std::string viewport_name =
            shared_channel ? "vp0" : "vp" + std::to_string(i);

        ndisplay::Node node;
        node.name = target.logical_name;
        node.host = target.host;
        node.window = {0, 0, kDefaultWidth, kDefaultHeight};

        ndisplay::Viewport viewport;
        viewport.name = viewport_name;
        viewport.region = {0, 0, kDefaultWidth, kDefaultHeight};
        viewport.allow_cross_gpu_transfer = true;
        viewport.projection.type = ndisplay::ProjectionType::kCustom;
        viewport.projection.custom_type = "renderstream";
        node.viewports.push_back(viewport);
        node.postprocess["rs"] = {"renderstream_capture", {}};
        cfg.nodes.push_back(std::move(node));
    }

    cfg.primary_node.id = targets.front().logical_name;
    cfg.primary_node.port_cluster_sync = 27010;
    cfg.primary_node.port_cluster_events_json = 27012;
    cfg.primary_node.port_cluster_events_binary = 27013;

    cfg.network.connect_retries_amount = "300";
    cfg.network.connect_retry_delay = "1000";
    cfg.network.game_start_barrier_timeout = "120000";
    cfg.network.frame_start_barrier_timeout = "120000";
    cfg.network.frame_end_barrier_timeout = "120000";
    cfg.network.render_sync_barrier_timeout = "120000";

    cfg.render_sync_policy = "None";
    cfg.input_sync_policy = "None";
    cfg.failover.enabled = true;

    const auto errors = ndisplay::Validate(cfg);
    if (!errors.empty())
        return std::unexpected(JoinErrors(errors));

    NdisplayPlan plan;
    try {
        ndisplay::to_json(plan.ndisplay, cfg);
    } catch (const std::exception& e) {
        return std::unexpected(std::string("nDisplay serialization failed: ") + e.what());
    }

    auto make_stream = [](const std::string& name, const std::string& channel,
                          int viewpoint) {
        return nlohmann::json{
            {"name", name},
            {"channel", channel},
            {"width", kDefaultWidth},
            {"height", kDefaultHeight},
            {"viewpoint", viewpoint},
        };
    };

    plan.streams = nlohmann::json::array();
    plan.node_streams.clear();
    plan.node_streams.reserve(targets.size());
    if (shared_channel) {
        const auto stream = make_stream("vp0", targets.front().channel, 0);
        plan.streams.push_back(stream);
        for (size_t i = 0; i < targets.size(); ++i)
            plan.node_streams.push_back(nlohmann::json::array({stream}));
    } else {
        for (size_t i = 0; i < targets.size(); ++i) {
            const auto stream = make_stream(
                "vp" + std::to_string(i), targets[i].channel, static_cast<int>(i));
            plan.streams.push_back(stream);
            plan.node_streams.push_back(nlohmann::json::array({stream}));
        }
    }

    return plan;
}
