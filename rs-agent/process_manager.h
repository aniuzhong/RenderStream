#pragma once

#include <cstdint>

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include <winsock2.h>
#include <Windows.h>

#include <asio.hpp>

class ProcessManager {
public:
    explicit ProcessManager(asio::io_context& io);
    ~ProcessManager();

    ProcessManager(const ProcessManager&) = delete;
    ProcessManager& operator=(const ProcessManager&) = delete;

    void StartPolling(std::chrono::milliseconds interval = std::chrono::seconds(2));
    void StopPolling();

    DWORD Launch(const std::wstring& exe_path, const std::wstring& args);
    bool Kill(DWORD pid);
    std::vector<DWORD> List() const;
    size_t Count() const;

    // Observability
    std::optional<DWORD> GetExitCode(DWORD pid) const;
    int64_t GetLaunchTimeMs(DWORD pid) const;  // 0 if not found or no launch time tracked
    int64_t GetExitTimeMs(DWORD pid) const;    // 0 if process still alive

    DWORD LastExitedPid() const;
    std::optional<DWORD> LastExitCode() const;
    int64_t LastExitTimeMs() const;

private:
    struct State;

    static void OnPoll(const std::shared_ptr<State>& state, uint64_t generation,
                       const std::error_code& ec);

    std::shared_ptr<State> state_;
};
