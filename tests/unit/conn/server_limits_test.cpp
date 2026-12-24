#include <gtest/gtest.h>

#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "forge/server.hpp"
#include "forge/socket.hpp"

using namespace forge;
using namespace std::chrono_literals;

namespace {

// Spawns one OS thread per submitted task and joins all threads on destruction.
class SpawnExecutor final : public Executor {
public:
    ~SpawnExecutor() override {
        std::lock_guard<std::mutex> lock(mtx_);
        for (auto& t : threads_) {
            if (t.joinable()) {
                t.join();
            }
        }
    }

    bool submit(std::function<void()> task) override {
        std::lock_guard<std::mutex> lock(mtx_);
        threads_.emplace_back(std::move(task));
        return true;
    }

private:
    std::mutex mtx_;
    std::vector<std::thread> threads_;
};

// Reads until "\r\n\r\n" + full Content-Length body arrives on a keep-alive socket.
std::string read_http_response(const Socket& sock) {
    std::string data;
    char buf[4096];

    while (data.find("\r\n\r\n") == std::string::npos) {
        std::size_t n = recv_some(sock, buf);
        if (n == 0) {
            return data;
        }
        data.append(buf, n);
    }

    const std::size_t header_end = data.find("\r\n\r\n");
    std::size_t content_length = 0;
    const std::string key = "Content-Length:";
    const std::size_t cl_pos = data.find(key);
    if (cl_pos != std::string::npos && cl_pos < header_end) {
        std::size_t val_start = cl_pos + key.size();
        while (val_start < header_end && data[val_start] == ' ') {
            ++val_start;
        }
        content_length = static_cast<std::size_t>(std::stoul(data.substr(val_start)));
    }

    const std::size_t total_needed = header_end + 4 + content_length;
    while (data.size() < total_needed) {
        std::size_t n = recv_some(sock, buf);
        if (n == 0) {
            break;
        }
        data.append(buf, n);
    }
    return data;
}

// Reads until the server closes the connection (EOF).
std::string read_until_eof(const Socket& sock) {
    std::string data;
    char buf[4096];
    while (true) {
        std::size_t n = recv_some(sock, buf);
        if (n == 0) {
            break;
        }
        data.append(buf, n);
    }
    return data;
}

http::Response ok_handler(const http::Request&) {
    return http::Response::text(200, "ok");
}

}  // namespace

TEST(ServerLimitsTest, RejectsConnectionsOverMaxConnectionsWith503) {
    SpawnExecutor exec;
    ServerOptions opts;
    opts.port = 0;
    opts.max_connections = 2;
    opts.idle_timeout = 5000ms;

    Server server(opts, ok_handler, exec);
    std::thread run_thread([&] { server.run(); });

    const std::string keepalive_req = "GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n";

    // Connect 2 clients and complete 1 keep-alive request on each so we know
    // Server::run() has accepted both and registered their FDs in open_fds_.
    Socket c1 = connect_tcp("127.0.0.1", server.port());
    send_all(c1, keepalive_req);
    EXPECT_NE(read_http_response(c1).find("HTTP/1.1 200"), std::string::npos);

    Socket c2 = connect_tcp("127.0.0.1", server.port());
    send_all(c2, keepalive_req);
    EXPECT_NE(read_http_response(c2).find("HTTP/1.1 200"), std::string::npos);

    // 3rd concurrent connection exceeds max_connections == 2 -> must get 503 + Retry-After: 1 and close.
    Socket c3 = connect_tcp("127.0.0.1", server.port());
    std::string resp3 = read_until_eof(c3);
    EXPECT_NE(resp3.find("HTTP/1.1 503"), std::string::npos) << resp3;
    EXPECT_NE(resp3.find("Retry-After: 1"), std::string::npos) << resp3;

    server.stop();
    run_thread.join();
}

TEST(ServerLimitsTest, StopWakesIdleKeepAliveWorkersInUnderOneSecond) {
    SpawnExecutor exec;
    ServerOptions opts;
    opts.port = 0;
    opts.idle_timeout = 10'000ms;  // 10 s idle timeout; stop() must NOT wait this long

    auto server = std::make_unique<Server>(opts, ok_handler, exec);
    const std::uint16_t port = server->port();
    std::thread run_thread([&] { server->run(); });

    // Open a keep-alive connection and complete 1 request so the worker is now
    // blocked inside recv_some() waiting for a second request.
    Socket client = connect_tcp("127.0.0.1", port);
    send_all(client, "GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n");
    EXPECT_NE(read_http_response(client).find("HTTP/1.1 200"), std::string::npos);

    const auto t0 = std::chrono::steady_clock::now();
    server->stop();
    run_thread.join();
    server.reset();  // ~Server() waits for active_tasks_ == 0
    const auto elapsed = std::chrono::steady_clock::now() - t0;

    EXPECT_LT(elapsed, 1000ms) << "Server took too long to stop with an idle keep-alive connection";
}

TEST(ServerLimitsTest, StopDoesNotHangWhenClientStopsReadingLargeResponse) {
    SpawnExecutor exec;
    ServerOptions opts;
    opts.port = 0;
    opts.idle_timeout = std::chrono::milliseconds{5'000};

    // Build a body large enough to fill loopback send/recv buffers and block in send_all()
    const std::string big_body(16 * 1024 * 1024, 'x');
    auto server = std::make_unique<Server>(
        opts,
        [&big_body](const http::Request&) {
            http::Response resp;
            resp.status = 200;
            resp.body = big_body;
            return resp;
        },
        exec);

    std::thread server_thread([&server]() { server->run(); });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    // Client sends GET and intentionally never reads the response
    Socket client = connect_tcp("127.0.0.1", server->port());
    send_all(client, "GET /big HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    const auto t0 = std::chrono::steady_clock::now();
    server->stop();
    if (server_thread.joinable()) {
        server_thread.join();
    }
    server.reset();  // ~Server() must finish while the client is still connected
    const auto elapsed = std::chrono::steady_clock::now() - t0;

    EXPECT_LT(elapsed, std::chrono::seconds{3});
}