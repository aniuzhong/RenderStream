#include "pipe_server.h"

#include <atomic>
#include <chrono>
#include <exception>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include <winsock2.h>
#include <Windows.h>
#include <wrl/wrappers/corewrappers.h>

#include <spdlog/spdlog.h>

#include "renderstream.hpp"
#include "utils/system.h"

namespace {
using Microsoft::WRL::Wrappers::Event;
using Microsoft::WRL::Wrappers::FileHandle;
}  // namespace

struct PipeServer::State {
    explicit State(asio::io_context& io_context) : io(io_context) {}

    asio::io_context& io;
    std::atomic<bool> running{false};
    std::atomic<uint64_t> generation{0};
    std::atomic<int64_t> last_connect_ms{0};

    std::mutex data_mutex;
    std::string current_data;

    // Current accept cycle state - only accessed on the io_context thread.
    FileHandle accept_pipe;
    OVERLAPPED accept_ov{};
    std::unique_ptr<asio::windows::object_handle> accept_event;
};

PipeServer::PipeServer(asio::io_context& io)
    : state_(std::make_shared<State>(io))
{}

void PipeServer::ResetAccept(const std::shared_ptr<State>& state) {
    state->accept_ov = {};
    state->accept_event.reset();
    if (state->accept_pipe.IsValid()) {
        CancelIo(state->accept_pipe.Get());
        state->accept_pipe.Close();
    }
}

PipeServer::~PipeServer() {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    auto state = std::move(state_);
    if (!state)
        return;

    state->running = false;
    const uint64_t generation = state->generation.fetch_add(1) + 1;

    if (state->io.stopped()) {
        if (state->generation.load() == generation)
            ResetAccept(state);
        return;
    }

    asio::post(state->io, [state, generation]() {
        if (state->generation.load() == generation)
            ResetAccept(state);
    });
}

void PipeServer::Start() {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    auto state = state_;
    if (!state || state->running.exchange(true))
        return;

    const uint64_t generation = state->generation.fetch_add(1) + 1;
    spdlog::info("pipe: starting persistent accept loop");
    asio::post(state->io, [state, generation]() {
        if (state->running.load() && state->generation.load() == generation)
            BeginAccept(state, generation);
    });
}

void PipeServer::Stop() {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    auto state = state_;
    if (!state || !state->running.exchange(false))
        return;

    const uint64_t generation = state->generation.fetch_add(1) + 1;
    spdlog::info("pipe: stopping...");
    asio::post(state->io, [state, generation]() {
        if (state->generation.load() != generation)
            return;
        ResetAccept(state);
        spdlog::info("pipe: stopped");
    });
}

void PipeServer::SetStreamData(std::string json) {
    std::lock_guard<std::mutex> lock(state_->data_mutex);
    state_->current_data = std::move(json);
}

bool PipeServer::Running() const {
    return state_->running.load();
}

int64_t PipeServer::LastConnectTime() const {
    return state_->last_connect_ms.load();
}

void PipeServer::ScheduleRetry(const std::shared_ptr<State>& state, uint64_t generation) {
    auto timer = std::make_shared<asio::steady_timer>(state->io);
    timer->expires_after(std::chrono::seconds(1));
    timer->async_wait([state, timer, generation](const std::error_code& ec) {
        if (!ec && state->running.load() && state->generation.load() == generation)
            PipeServer::BeginAccept(state, generation);
    });
}

void PipeServer::BeginAccept(const std::shared_ptr<State>& state, uint64_t generation) {
    if (!state->running.load() || state->generation.load() != generation)
        return;

    // Clean up any resources left over from an earlier cycle.
    ResetAccept(state);

    FileHandle pipe(CreateNamedPipeW(
        rs::kStreamsPipeName,
        PIPE_ACCESS_OUTBOUND | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE,
        PIPE_UNLIMITED_INSTANCES,
        4096, 4096, 0, nullptr));

    if (!pipe.IsValid()) {
        spdlog::error("pipe: CreateNamedPipeW failed (err={})", GetLastError());
        ScheduleRetry(state, generation);
        return;
    }

    Event ov_event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!ov_event.IsValid()) {
        spdlog::error("pipe: CreateEventW failed (err={})", GetLastError());
        ScheduleRetry(state, generation);
        return;
    }

    state->accept_ov = {};
    state->accept_ov.hEvent = ov_event.Get();

    const BOOL connected = ConnectNamedPipe(pipe.Get(), &state->accept_ov);
    const DWORD err = GetLastError();

    if (!connected && err == ERROR_IO_PENDING) {
        state->accept_pipe = std::move(pipe);

        // Transfer event ownership to asio only after it has accepted the handle.
        std::unique_ptr<asio::windows::object_handle> event_handle;
        try {
            event_handle = std::make_unique<asio::windows::object_handle>(
                state->io, ov_event.Get());
        } catch (const std::exception& ex) {
            ResetAccept(state);
            spdlog::error("pipe: failed to wrap accept event: {}", ex.what());
            ScheduleRetry(state, generation);
            return;
        }
        ov_event.Detach();
        state->accept_event = std::move(event_handle);

        std::weak_ptr<State> weak_state = state;
        state->accept_event->async_wait(
            [weak_state, generation](const std::error_code& ec) {
                if (auto locked = weak_state.lock())
                    PipeServer::OnAcceptComplete(locked, generation, ec);
            });
    } else if (connected || err == ERROR_PIPE_CONNECTED) {
        // Client was already waiting - proceed with the write path.
        state->accept_ov = {};
        HANDLE raw_pipe = pipe.Detach();
        StartWrite(state, raw_pipe);
    } else {
        state->accept_ov = {};
        spdlog::error("pipe: ConnectNamedPipe failed (err={})", err);
        ScheduleRetry(state, generation);
    }
}

void PipeServer::StartWrite(const std::shared_ptr<State>& state, HANDLE pipe) {
    auto stream = std::make_shared<asio::windows::stream_handle>(state->io);
    stream->assign(pipe);

    std::string data;
    {
        std::lock_guard<std::mutex> lock(state->data_mutex);
        data = state->current_data;
    }
    if (data.empty())
        data = "{\"streams\":[]}";

    auto buf = std::make_shared<std::string>(std::move(data));
    const uint64_t generation = state->generation.load();
    spdlog::info("pipe: client connected, sending {} bytes", buf->size());
    asio::async_write(*stream, asio::buffer(*buf),
        [state, stream, buf, generation](const std::error_code& write_ec, size_t written) {
            if (!write_ec) {
                spdlog::info("pipe: sent {} bytes", written);
                if (state->running.load() && state->generation.load() == generation)
                    state->last_connect_ms =
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch()).count();
            } else if (state->running.load()) {
                spdlog::error("pipe: async_write failed: {}", write_ec.message());
            }
            // stream dtor closes the pipe handle.
            if (state->running.load() && state->generation.load() == generation)
                PipeServer::BeginAccept(state, generation);
        });
}

void PipeServer::OnAcceptComplete(const std::shared_ptr<State>& state, uint64_t generation,
                                  const std::error_code& ec) {
    if (state->generation.load() != generation)
        return;

    if (ec || !state->running.load()) {
        // Cancelled or failed.
        ResetAccept(state);
        return;
    }

    // Client connected - finalize overlapped operation.
    DWORD bytes = 0;
    GetOverlappedResult(state->accept_pipe.Get(), &state->accept_ov, &bytes, FALSE);

    state->accept_ov = {};
    state->accept_event.reset();  // object_handle closes the event handle

    if (!state->accept_pipe.IsValid())
        return;

    HANDLE pipe = state->accept_pipe.Detach();
    StartWrite(state, pipe);
}
