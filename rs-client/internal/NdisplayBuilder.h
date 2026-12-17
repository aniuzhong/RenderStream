#pragma once

#include <expected>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

struct NdisplayTarget {
    std::string logical_name;
    std::string host;
    std::string channel;
};

struct NdisplayPlan {
    nlohmann::json ndisplay;
    // All streams, in target order. Shared-channel plans contain one stream.
    nlohmann::json streams;
    // Streams to send to each node's local rs-agent pipe. Each node only
    // receives streams for the viewports defined on that local cluster node.
    std::vector<nlohmann::json> node_streams;
};

std::expected<NdisplayPlan, std::string>
BuildNdisplayPlan(const std::vector<NdisplayTarget>& targets);
