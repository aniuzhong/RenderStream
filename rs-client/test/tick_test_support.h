#pragma once

#include <asio.hpp>
#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <istream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

// Owns an io_context and its worker thread. Declare it after the objects that
// reference the io_context so it is destroyed (and joined) first.
class ScopedIoRunner {
public:
    explicit ScopedIoRunner(std::shared_ptr<asio::io_context> io)
        : io_(std::move(io))
        , work_(asio::make_work_guard(*io_))
        , thread_([this] { io_->run(); }) {}

    ~ScopedIoRunner() {
        Stop();
    }

    ScopedIoRunner(const ScopedIoRunner&) = delete;
    ScopedIoRunner& operator=(const ScopedIoRunner&) = delete;

    void Stop() {
        work_.reset();
        io_->stop();
        if (thread_.joinable())
            thread_.join();
    }

private:
    std::shared_ptr<asio::io_context> io_;
    asio::executor_work_guard<asio::io_context::executor_type> work_;
    std::thread thread_;
};

class MockTickServer {
public:
    MockTickServer() : acceptor_(io_), socket_(io_) {
        std::error_code ec;
        acceptor_.open(asio::ip::tcp::v4(), ec);
        acceptor_.set_option(asio::socket_base::reuse_address(true), ec);
        acceptor_.bind(
            asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), 0), ec);
        acceptor_.listen(asio::socket_base::max_listen_connections, ec);
        port_ = acceptor_.local_endpoint().port();

        acceptor_.async_accept(socket_, [this](const std::error_code& accept_ec) {
            if (!accept_ec)
                BeginRead();
        });
        thread_ = std::thread([this] { io_.run(); });
    }

    ~MockTickServer() {
        Stop();
    }

    uint16_t Port() const { return port_; }

    void Stop() {
        io_.stop();
        if (thread_.joinable())
            thread_.join();
        std::error_code ec;
        if (acceptor_.is_open())
            acceptor_.close(ec);
        if (socket_.is_open())
            socket_.close(ec);
    }

    void SendLine(std::string line) {
        asio::post(io_, [this, line = std::move(line)]() mutable {
            if (!socket_.is_open())
                return;
            write_queue_.push_back(std::move(line) + "\n");
            BeginWrite();
        });
    }

    void CloseConnection() {
        asio::post(io_, [this] {
            std::error_code ec;
            if (socket_.is_open()) {
                socket_.shutdown(asio::ip::tcp::socket::shutdown_both, ec);
                socket_.close(ec);
            }
        });
    }

    bool WaitForLines(std::size_t count, std::chrono::milliseconds timeout = 2000ms) {
        std::unique_lock<std::mutex> lock(mutex_);
        return cv_.wait_for(lock, timeout, [&] { return lines_.size() >= count; });
    }

    std::vector<std::string> Lines() {
        std::lock_guard<std::mutex> lock(mutex_);
        return lines_;
    }

private:
    void BeginRead() {
        asio::async_read_until(
            socket_, read_buf_, '\n',
            [this](const std::error_code& ec, std::size_t) {
                if (ec)
                    return;
                std::istream is(&read_buf_);
                std::string line;
                std::getline(is, line);
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    lines_.push_back(std::move(line));
                }
                cv_.notify_all();
                BeginRead();
            });
    }

    void BeginWrite() {
        if (writing_ || write_queue_.empty() || !socket_.is_open())
            return;
        writing_ = true;
        asio::async_write(
            socket_, asio::buffer(write_queue_.front()),
            [this](const std::error_code& ec, std::size_t) {
                writing_ = false;
                if (ec)
                    return;
                if (!write_queue_.empty())
                    write_queue_.pop_front();
                BeginWrite();
            });
    }

    asio::io_context io_;
    asio::ip::tcp::acceptor acceptor_;
    asio::ip::tcp::socket socket_;
    asio::streambuf read_buf_;
    std::deque<std::string> write_queue_;
    bool writing_ = false;
    std::thread thread_;
    uint16_t port_ = 0;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<std::string> lines_;
};

template <typename Predicate>
bool WaitFor(Predicate predicate, std::chrono::milliseconds timeout = 2000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate())
            return true;
        std::this_thread::sleep_for(5ms);
    }
    return predicate();
}

inline uint16_t FindUnusedLocalPort() {
    asio::io_context io;
    asio::ip::tcp::acceptor acceptor(io);
    std::error_code ec;
    acceptor.open(asio::ip::tcp::v4(), ec);
    acceptor.bind(
        asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), 0), ec);
    const uint16_t port = acceptor.local_endpoint().port();
    acceptor.close(ec);
    return port;
}
