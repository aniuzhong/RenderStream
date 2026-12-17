#include "process_manager.h"

#include <Windows.h>
#include <wrl/wrappers/corewrappers.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "utils/system.h"

namespace {
void SaveLastExit(DWORD pid, DWORD exit_code, int64_t exit_time_ms) {
    try {
        auto dir = rs::utils::AgentDataDir();
        std::filesystem::create_directories(dir);
        auto path = dir / L"last_exit.json";

        nlohmann::json j;
        j["pid"] = pid;
        j["exit_code"] = static_cast<int>(exit_code);
        j["exited_at"] = exit_time_ms;

        std::ofstream of(path);
        of << j.dump();
    } catch (...) {
    }
}
}  // namespace

struct ProcessManager::State {
    using UniqueHandle = Microsoft::WRL::Wrappers::HandleT<
        Microsoft::WRL::Wrappers::HandleTraits::HANDLENullTraits>;

    struct TrackedProcess {
        DWORD        pid = 0;
        UniqueHandle handle;
        int64_t      launch_time_ms = 0;
    };

    explicit State(asio::io_context& io)
        : poll_timer(io)
    {}

    asio::steady_timer poll_timer;
    std::chrono::milliseconds poll_interval{2000};
    std::vector<TrackedProcess> processes;
    std::mutex mutex;
    bool polling = false;
    uint64_t generation = 0;

    // Last exited process info (persists until next process starts)
    DWORD last_exited_pid = 0;
    std::optional<DWORD> last_exit_code;
    int64_t last_exit_time_ms = 0;
};

ProcessManager::ProcessManager(asio::io_context& io)
    : state_(std::make_shared<State>(io))
{}

ProcessManager::~ProcessManager() {
    StopPolling();
}

void ProcessManager::StartPolling(std::chrono::milliseconds interval) {
    auto state = state_;
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->polling)
        return;
    state->polling = true;
    state->poll_interval = interval;
    const uint64_t generation = ++state->generation;
    state->poll_timer.expires_after(interval);
    std::weak_ptr<State> weak = state;
    state->poll_timer.async_wait([weak, generation](const std::error_code& ec) {
        if (auto locked = weak.lock())
            ProcessManager::OnPoll(locked, generation, ec);
    });
}

void ProcessManager::StopPolling() {
    auto state = state_;
    std::lock_guard<std::mutex> lock(state->mutex);
    if (!state->polling)
        return;
    state->polling = false;
    ++state->generation;
    state->poll_timer.cancel();
}

DWORD ProcessManager::Launch(const std::wstring& exe_path, const std::wstring& args) {
    std::wstring cmd = std::format(L"\"{}\" {}", exe_path, args);
    std::wstring cmd_buf = cmd;

    STARTUPINFOW si = {sizeof(si)};
    PROCESS_INFORMATION pi = {};

    if (!CreateProcessW(nullptr, cmd_buf.data(), nullptr, nullptr, FALSE,
                        CREATE_NEW_CONSOLE, nullptr, nullptr, &si, &pi)) {
        return 0;
    }

    State::UniqueHandle thread_handle(pi.hThread);
    State::UniqueHandle process_handle(pi.hProcess);
    const DWORD pid = pi.dwProcessId;

    auto state = state_;
    std::lock_guard<std::mutex> lock(state->mutex);
    // Clear last-exited info when a new process starts
    state->last_exited_pid = 0;
    state->last_exit_code.reset();
    state->last_exit_time_ms = 0;

    state->processes.push_back(State::TrackedProcess{
        pid,
        std::move(process_handle),
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count()});
    return pid;
}

bool ProcessManager::Kill(DWORD pid) {
    auto state = state_;
    std::lock_guard<std::mutex> lock(state->mutex);
    auto it = std::ranges::find_if(state->processes,
        [pid](const State::TrackedProcess& p) { return p.pid == pid; });
    if (it == state->processes.end())
        return false;

    TerminateProcess(it->handle.Get(), 1);
    WaitForSingleObject(it->handle.Get(), 5000);

    DWORD exit_code = 0;
    GetExitCodeProcess(it->handle.Get(), &exit_code);
    state->last_exited_pid = it->pid;
    state->last_exit_code = exit_code;
    state->last_exit_time_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    SaveLastExit(it->pid, exit_code, state->last_exit_time_ms);
    state->processes.erase(it);
    return true;
}

std::vector<DWORD> ProcessManager::List() const {
    auto state = state_;
    std::lock_guard<std::mutex> lock(state->mutex);
    return state->processes
         | std::views::transform([](const State::TrackedProcess& p) { return p.pid; })
         | std::ranges::to<std::vector<DWORD>>();
}

size_t ProcessManager::Count() const {
    auto state = state_;
    std::lock_guard<std::mutex> lock(state->mutex);
    return state->processes.size();
}

std::optional<DWORD> ProcessManager::GetExitCode(DWORD pid) const {
    auto state = state_;
    std::lock_guard<std::mutex> lock(state->mutex);
    // If it's the last tracked PID that exited, return stored exit code
    if (pid == state->last_exited_pid)
        return state->last_exit_code;
    return std::nullopt;  // still alive or not found
}

int64_t ProcessManager::GetLaunchTimeMs(DWORD pid) const {
    auto state = state_;
    std::lock_guard<std::mutex> lock(state->mutex);
    auto it = std::ranges::find_if(state->processes,
        [pid](const State::TrackedProcess& p) { return p.pid == pid; });
    if (it != state->processes.end())
        return it->launch_time_ms;
    return 0;
}

int64_t ProcessManager::GetExitTimeMs(DWORD pid) const {
    auto state = state_;
    std::lock_guard<std::mutex> lock(state->mutex);
    // Check if alive
    if (std::ranges::any_of(state->processes,
            [pid](const State::TrackedProcess& p) { return p.pid == pid; }))
        return 0;
    if (pid == state->last_exited_pid)
        return state->last_exit_time_ms;
    return 0;
}

DWORD ProcessManager::LastExitedPid() const {
    auto state = state_;
    std::lock_guard<std::mutex> lock(state->mutex);
    return state->last_exited_pid;
}

std::optional<DWORD> ProcessManager::LastExitCode() const {
    auto state = state_;
    std::lock_guard<std::mutex> lock(state->mutex);
    return state->last_exit_code;
}

int64_t ProcessManager::LastExitTimeMs() const {
    auto state = state_;
    std::lock_guard<std::mutex> lock(state->mutex);
    return state->last_exit_time_ms;
}

void ProcessManager::OnPoll(const std::shared_ptr<State>& state, uint64_t generation,
                            const std::error_code& ec) {
    if (ec)
        return;

    std::lock_guard<std::mutex> lock(state->mutex);
    if (!state->polling || state->generation != generation)
        return;

    auto it = state->processes.begin();
    while (it != state->processes.end()) {
        if (WaitForSingleObject(it->handle.Get(), 0) == WAIT_OBJECT_0) {
            DWORD exit_code = 0;
            GetExitCodeProcess(it->handle.Get(), &exit_code);

            state->last_exited_pid = it->pid;
            state->last_exit_code = exit_code;
            state->last_exit_time_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            SaveLastExit(it->pid, exit_code, state->last_exit_time_ms);

            it = state->processes.erase(it);
        } else {
            ++it;
        }
    }

    // Re-schedule
    state->poll_timer.expires_after(state->poll_interval);
    std::weak_ptr<State> weak = state;
    state->poll_timer.async_wait([weak, generation](const std::error_code& ec2) {
        if (auto locked = weak.lock())
            ProcessManager::OnPoll(locked, generation, ec2);
    });
}
