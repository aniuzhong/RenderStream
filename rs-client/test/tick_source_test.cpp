#include "tick_source.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <istream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <asio.hpp>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

using namespace std::chrono_literals;

namespace {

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

    bool WaitForLines(size_t count, std::chrono::milliseconds timeout = 2000ms) {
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
            [this](const std::error_code& ec, size_t) {
                if (ec)
                    return;
                std::istream is(&read_buf_);
                std::string line;
                std::getline(is, line);
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    lines_.push_back(line);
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
            [this](const std::error_code& ec, size_t) {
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

int ParseScene(const std::string& line) {
    return nlohmann::json::parse(line).value("scene", -1);
}

} // namespace

TEST_CASE("TickSource runs background ticks with deterministic frame times") {
    MockTickServer server;

    rs::TickSource::Options options;
    options.fps = 100.0;
    options.tick_port = server.Port();

    rs::TickSource source(options);

    std::mutex builder_mutex;
    std::vector<double> builder_times;
    std::thread::id builder_thread;
    std::atomic<size_t> builder_count{0};

    source.SetRequestBuilder([&](double t, rs::Request& req) {
        {
            std::lock_guard<std::mutex> lock(builder_mutex);
            builder_times.push_back(t);
            builder_thread = std::this_thread::get_id();
        }
        builder_count.fetch_add(1);
        req.scene = 3;
        req.cameras.resize(1);
        req.cameras[0].id = 9;
    });

    REQUIRE(source.Connect("127.0.0.1").has_value());
    REQUIRE(source.Start().has_value());
    REQUIRE(server.WaitForLines(3));
    REQUIRE(WaitFor([&] { return builder_count.load() >= 3; }));

    source.Stop();
    const auto result = source.Wait();
    REQUIRE(result.has_value());
    REQUIRE(*result == rs::TickSource::StopReason::Stopped);
    REQUIRE(source.GetState() == rs::TickSource::State::Stopped);

    const auto lines = server.Lines();
    REQUIRE(lines.size() >= 3);
    for (size_t i = 0; i < 3; ++i) {
        const auto j = nlohmann::json::parse(lines[i]);
        REQUIRE(j["t"].get<double>() == Catch::Approx(static_cast<double>(i) / 100.0).margin(1e-9));
        REQUIRE(j["scene"] == 3);
        REQUIRE(j["cameras"][0]["id"] == 9);
    }

    {
        std::lock_guard<std::mutex> lock(builder_mutex);
        REQUIRE(builder_thread != std::this_thread::get_id());
        REQUIRE(builder_times.size() >= 3);
        for (size_t i = 0; i < 3; ++i)
            REQUIRE(builder_times[i] == Catch::Approx(static_cast<double>(i) / 100.0).margin(1e-9));
    }
}

TEST_CASE("TickSource reports protocol events and connection loss") {
    MockTickServer server;

    rs::TickSource::Options options;
    options.fps = 100.0;
    options.tick_port = server.Port();

    rs::TickSource source(options);
    source.SetRequestBuilder([](double, rs::Request&) {});

    std::mutex events_mutex;
    std::vector<rs::TickSource::TickEvent> events;
    std::thread::id handler_thread;

    source.SetEventHandler([&](const rs::TickSource::TickEvent& event) {
        std::lock_guard<std::mutex> lock(events_mutex);
        events.push_back(event);
        handler_thread = std::this_thread::get_id();
    });

    REQUIRE(source.Connect("127.0.0.1").has_value());
    REQUIRE(source.Start().has_value());
    REQUIRE(server.WaitForLines(1));

    server.SendLine("not json");
    server.SendLine(R"({"type":"Status","text":"ready"})");
    server.SendLine(R"({"type":"Log","text":"hello"})");
    server.SendLine(R"({"type":"ProfilingData","entries":[{"name":"Frame Time","value":16.0}]})");
    server.SendLine(R"({"type":"FrameResponseData","tTracked":1.5,"camera":{"id":42,"x":1.0,"y":2.0,"z":3.0}})");

    auto find_event = [&](auto predicate) {
        std::lock_guard<std::mutex> lock(events_mutex);
        for (const auto& event : events) {
            if (predicate(event))
                return true;
        }
        return false;
    };

    REQUIRE(WaitFor([&] {
        return find_event([](const auto& e) { return std::holds_alternative<rs::TickSource::StatusEvent>(e); })
            && find_event([](const auto& e) { return std::holds_alternative<rs::TickSource::LogEvent>(e); })
            && find_event([](const auto& e) { return std::holds_alternative<rs::TickSource::ProfilingEvent>(e); })
            && find_event([](const auto& e) { return std::holds_alternative<rs::TickSource::FrameAckEvent>(e); });
    }));

    {
        std::lock_guard<std::mutex> lock(events_mutex);
        REQUIRE(handler_thread != std::this_thread::get_id());

        bool status_ok = false;
        bool log_ok = false;
        bool profiling_ok = false;
        bool ack_ok = false;
        for (const auto& event : events) {
            if (const auto* e = std::get_if<rs::TickSource::StatusEvent>(&event))
                status_ok = e->text == "ready";
            if (const auto* e = std::get_if<rs::TickSource::LogEvent>(&event))
                log_ok = e->text == "hello";
            if (const auto* e = std::get_if<rs::TickSource::ProfilingEvent>(&event))
                profiling_ok = e->json.find("ProfilingData") != std::string::npos;
            if (const auto* e = std::get_if<rs::TickSource::FrameAckEvent>(&event))
                ack_ok = e->ack.tTracked == 1.5 && e->ack.camera.id == 42;
        }
        REQUIRE(status_ok);
        REQUIRE(log_ok);
        REQUIRE(profiling_ok);
        REQUIRE(ack_ok);
    }

    server.CloseConnection();
    const auto result = source.Wait();
    REQUIRE(result.has_value());
    REQUIRE(*result == rs::TickSource::StopReason::Error);

    REQUIRE(find_event([](const auto& e) {
        const auto* connection = std::get_if<rs::TickSource::ConnectionEvent>(&e);
        return connection &&
            (connection->type == rs::TickSource::ConnectionEvent::Type::Disconnected ||
             connection->type == rs::TickSource::ConnectionEvent::Type::Error);
    }));
}

TEST_CASE("TickSource can Stop from an event handler") {
    MockTickServer server;

    rs::TickSource::Options options;
    options.fps = 100.0;
    options.tick_port = server.Port();

    rs::TickSource source(options);
    source.SetRequestBuilder([](double, rs::Request&) {});

    std::atomic<int> status_count{0};
    source.SetEventHandler([&](const rs::TickSource::TickEvent& event) {
        if (std::holds_alternative<rs::TickSource::StatusEvent>(event)) {
            ++status_count;
            source.Stop();
        }
    });

    REQUIRE(source.Connect("127.0.0.1").has_value());
    REQUIRE(source.Start().has_value());
    REQUIRE(server.WaitForLines(1));
    server.SendLine(R"({"type":"Status","text":"stop-now"})");

    REQUIRE(WaitFor([&] { return status_count.load() == 1; }));

    const auto result = source.Wait();
    REQUIRE(result.has_value());
    REQUIRE(*result == rs::TickSource::StopReason::Stopped);
    REQUIRE(source.GetState() == rs::TickSource::State::Stopped);
    REQUIRE(status_count.load() == 1);
}

TEST_CASE("TickSource Post updates frame content on the tick thread") {
    MockTickServer server;

    rs::TickSource::Options options;
    options.fps = 100.0;
    options.tick_port = server.Port();

    rs::TickSource source(options);
    std::string state = "initial";

    source.SetRequestBuilder([&](double, rs::Request& req) {
        req.scene = state == "updated" ? 2 : 1;
    });

    REQUIRE(source.Connect("127.0.0.1").has_value());
    REQUIRE(source.Start().has_value());
    REQUIRE(server.WaitForLines(1));
    REQUIRE(ParseScene(server.Lines()[0]) == 1);

    REQUIRE(source.Post([&] { state = "updated"; }));
    REQUIRE(WaitFor([&] {
        const auto lines = server.Lines();
        for (const auto& line : lines) {
            if (ParseScene(line) == 2)
                return true;
        }
        return false;
    }));

    source.Stop();
    const auto result = source.Wait();
    REQUIRE(result.has_value());
    REQUIRE(*result == rs::TickSource::StopReason::Stopped);
    REQUIRE_FALSE(source.Post([] {}));
}

TEST_CASE("TickSource Start(duration) stops with Timeout") {
    MockTickServer server;

    rs::TickSource::Options options;
    options.fps = 100.0;
    options.tick_port = server.Port();

    rs::TickSource source(options);
    source.SetRequestBuilder([](double, rs::Request&) {});

    REQUIRE(source.Connect("127.0.0.1").has_value());
    REQUIRE(source.Start(100ms).has_value());

    const auto result = source.Wait();
    REQUIRE(result.has_value());
    REQUIRE(*result == rs::TickSource::StopReason::Timeout);
    REQUIRE(source.GetState() == rs::TickSource::State::Stopped);
}

TEST_CASE("TickSource validates options and requires connection") {
    {
        rs::TickSource::Options options;
        options.fps = 0.0;
        options.tick_port = 19580;
        rs::TickSource source(options);
        const auto result = source.Start();
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error() == std::make_error_code(std::errc::invalid_argument));
    }

    {
        rs::TickSource::Options options;
        options.tick_port = 0;
        rs::TickSource source(options);
        const auto result = source.Connect("127.0.0.1");
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error() == std::make_error_code(std::errc::invalid_argument));
    }

    {
        rs::TickSource::Options options;
        options.tick_port = 19581;
        rs::TickSource source(options);
        const auto result = source.Start();
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error() == std::make_error_code(std::errc::not_connected));
    }
}
