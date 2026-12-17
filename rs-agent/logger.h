#pragma once

#include <filesystem>
#include <memory>
#include <string>

#include "utils/system.h"

#include <spdlog/spdlog.h>
#include <spdlog/sinks/rotating_file_sink.h>

namespace rs::server {

inline void InitLogger() {
    auto log_dir = rs::utils::AgentDataDir() / L"logs";
    std::filesystem::create_directories(log_dir);

    auto log_path = (log_dir / L"rs-agent.log").string();

    auto file_sink = std::make_shared<spdlog::sinks::rotating_file_sink_mt>( log_path, 1024 * 1024 * 5, 3);

    auto logger = std::make_shared<spdlog::logger>("rs-agent", file_sink);
    logger->set_level(spdlog::level::info);
    logger->set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%l] %v");
    logger->flush_on(spdlog::level::info);
    spdlog::set_default_logger(logger);

    spdlog::info("log path: {}", log_path);
}

} // namespace rs::server
