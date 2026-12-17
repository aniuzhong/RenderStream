#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>

#include <winsock2.h>
#include <Windows.h>

#include "encoding.h"

namespace rs::utils {

inline std::filesystem::path LocalAppDataDir() {
    wchar_t buf[MAX_PATH]{};
    const DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    if (len > 0 && len < MAX_PATH)
        return std::filesystem::path(buf);
    return std::filesystem::temp_directory_path();
}

inline std::filesystem::path AgentDataDir() {
    return LocalAppDataDir() / L"rs-agent";
}

inline std::string HostnameUtf8() {
    constexpr DWORD kBufSize = 256;
    wchar_t buf[kBufSize]{};
    DWORD len = kBufSize;
    if (!GetComputerNameW(buf, &len))
        return {};
    return wstring_to_utf8(std::wstring(buf, len));
}

inline int64_t NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

} // namespace rs::utils
