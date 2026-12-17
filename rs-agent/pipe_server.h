#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>

#include <winsock2.h>
#include <Windows.h>

#include <asio.hpp>

class PipeServer {
public:
    explicit PipeServer(asio::io_context& io);
    ~PipeServer();
    PipeServer(const PipeServer&) = delete;
    PipeServer& operator=(const PipeServer&) = delete;

    void Start();
    void Stop();
    void SetStreamData(std::string json);

    bool Running() const;

    // Unix timestamp (ms) of last client connect, 0 if never in this session.
    int64_t LastConnectTime() const;

private:
    struct State;

    static void BeginAccept(const std::shared_ptr<State>& state, uint64_t generation);
    static void ScheduleRetry(const std::shared_ptr<State>& state, uint64_t generation);
    static void OnAcceptComplete(const std::shared_ptr<State>& state, uint64_t generation,
                                 const std::error_code& ec);
    static void StartWrite(const std::shared_ptr<State>& state, HANDLE pipe);
    static void ResetAccept(const std::shared_ptr<State>& state);

    std::mutex lifecycle_mutex_;
    std::shared_ptr<State> state_;
};
