#pragma once

#include <format>
#include <string>
#include <utility>

#include "renderstream.h"

namespace rs {
namespace log {

void SetInfoCallback(logger_t fn);
void SetErrorCallback(logger_t fn);
void SetVerboseCallback(logger_t fn);

void ClearInfoCallback();
void ClearErrorCallback();
void ClearVerboseCallback();

logger_t GetInfoCallback();
logger_t GetErrorCallback();
logger_t GetVerboseCallback();

template <typename... Args>
inline void Info(std::format_string<Args...> fmt, Args&&... args) {
    if (auto callback = GetInfoCallback())
        callback(std::format(fmt, std::forward<Args>(args)...).c_str());
}

template <typename... Args>
inline void Error(std::format_string<Args...> fmt, Args&&... args) {
    if (auto callback = GetErrorCallback())
        callback(std::format(fmt, std::forward<Args>(args)...).c_str());
}

template <typename... Args>
inline void Verbose(std::format_string<Args...> fmt, Args&&... args) {
    if (auto callback = GetVerboseCallback())
        callback(std::format(fmt, std::forward<Args>(args)...).c_str());
}

}  // namespace log
}  // namespace rs
