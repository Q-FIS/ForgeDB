#include "forge/server.hpp"

#include <sys/socket.h>
#include <sys/time.h>

#include <cerrno>
#include <chrono>
#include <exception>
#include <system_error>
#include <thread>
#include <utility>

#include "forge/check.hpp"

namespace forge {

namespace {

// Configures a kernel-level read timeout (SO_RCVTIMEO) on an accepted client socket
void set_recv_timeout(const Socket& sock, std::chrono::milliseconds timeout) {
    if (timeout.count() <= 0) {
        return;  // Linux treats {0, 0} as infinite wait; skip if timeout is disabled (<= 0)
    }

    auto secs = std::chrono::duration_cast<std::chrono::seconds>(timeout);               // Extract whole seconds
    auto usecs = std::chrono::duration_cast<std::chrono::microseconds>(timeout - secs);  // Extract leftover microseconds

    // Guard against sub-millisecond values rounding to {0, 0} (which Linux treats as infinite)
    if (secs.count() == 0 && usecs.count() == 0) {
        usecs = std::chrono::microseconds{1};  // Clamp to 1 microsecond (smallest non-zero Linux timer)
    }

    timeval tv{};                                          // Zero-initialize POSIX timeval struct
    tv.tv_sec = static_cast<time_t>(secs.count());         // Populate whole seconds field
    tv.tv_usec = static_cast<suseconds_t>(usecs.count());  // Populate remaining microseconds (0 to 999,999)

    forge::check(
        ::setsockopt(sock.fd(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)),  // Apply receive deadline to client socket
        "setsockopt(SO_RCVTIMEO)"                                           // Error context if syscall returns -1
    );
}

// Sends an HTTP 503 Service Unavailable response with Retry-After: 1 and Connection: close
void send_service_unavailable(const Socket& sock) {
    try {
        http::Response busy = http::Response::error(503, "server busy");  // Build 503 error response
        busy.headers.push_back({"Retry-After", "1"});                     // Tell client to retry after 1s
        send_all(sock, http::serialize(busy, false));                     // Send 503 with Connection: close
    } catch (const std::system_error&) {
        // Ignore write errors if client already disconnected before receiving 503
    }
}

}  // namespace

// RAII guard: untracks FD, closes Socket under mtx_, and decrements active_tasks_ when worker exits
struct Server::TaskGuard {
    Server& server;  // Reference to parent Server owning open_fds_ and active_tasks_
    Socket& conn;    // Sole Socket owner for this client connection

    ~TaskGuard() {
        std::lock_guard<std::mutex> lock(server.mtx_);  // Keep lock held through close() and notify_all()
        if (conn.fd() != -1) {
            server.open_fds_.erase(conn.fd());          // 1. Remove FD from active set FIRST
        }
        {
            Socket closing = std::move(conn);           // 2. Destroyed immediately -> ::close(fd) runs inside mtx_
        }
        --server.active_tasks_;                         // 3. Decrement worker task counter
        server.cv_.notify_all();                        // 4. Wake ~Server() while still holding mtx_ so cv_ cannot be destroyed first
    }
};

Server::Server(ServerOptions options, Handler handler, Executor& executor)
    : options_(std::move(options)),                         // Move config struct to avoid extra string copies
      handler_(std::move(handler)),                         // Move APP request handler callback into member
      executor_(executor),                                  // Bind reference to POOL executor
      listener_(listen_tcp(options_.host, options_.port)),  // Open, bind, and listen on TCP socket (CONN-1)
      port_(local_port(listener_)) {}                       // Cache actual bound port (handles options_.port == 0)

Server::~Server() {
    stop();  // Ensure listener is shut down even if caller forgot to call stop()

    std::unique_lock<std::mutex> lock(mtx_);                // Acquire mutex required by condition_variable::wait
    const auto done = [this] { return active_tasks_ == 0; };
    if (!cv_.wait_for(lock, std::chrono::milliseconds(500), done)) {
        for (int fd : open_fds_) {
            ::shutdown(fd, SHUT_RDWR);  // Also wakes workers blocked in ::send()
        }
        cv_.wait(lock, done);
    }
}

std::uint16_t Server::port() const {
    return port_;  // Return cached port safely without querying the socket FD
}

void Server::stop() {
    // exchange(true) atomically sets stopped_ = true and returns old value; only first caller runs shutdown
    if (!stopped_.exchange(true)) {
        if (listener_.fd() != -1) {                 // Guard against invalid/moved-from socket FD
            ::shutdown(listener_.fd(), SHUT_RDWR);  // Wake blocked ::accept() without freeing FD number early
        }

        std::lock_guard<std::mutex> lock(mtx_);     // Synchronize with open_fds_ inserts/erasures
        for (int fd : open_fds_) {
            ::shutdown(fd, SHUT_RD);                // Wake workers blocked in ::recv() (returns 0 / EOF)
        }
    }
}

void Server::run() {
    while (!stopped_.load()) {  // Loop accepting clients until stop() flips stopped_ to true
        Socket client;
        try {
            client = accept_client(listener_);  // Block in ::accept() until a client connects (CONN-1)
        } catch (const std::system_error& e) {
            if (stopped_.load()) {
                break;  // ::accept() woke up because stop() called ::shutdown(); exit cleanly
            }
            const int err = e.code().value();
            if (err == ECONNABORTED || err == EPROTO) {
                continue;  // Client gave up before we accepted it
            }
            if (err == EMFILE || err == ENFILE || err == ENOBUFS || err == ENOMEM) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                continue;  // Out of resources for a moment; back off and retry
            }
            throw;  // Real bug (e.g., EBADF, EINVAL)
        }

        // Enforce hard cap on concurrent open connections
        bool at_capacity = false;
        {
            std::lock_guard<std::mutex> lock(mtx_);
            if (stopped_.load()) {
                break;  // Guard against race if stop() ran right as accept_client() returned
            }
            if (open_fds_.size() >= options_.max_connections) {
                at_capacity = true;
            }
        }

        if (at_capacity) {
            send_service_unavailable(client);  // Reply 503 + Retry-After: 1; local client closes on continue
            continue;
        }

        try {
            set_recv_timeout(client, options_.idle_timeout);  // Arm kernel SO_RCVTIMEO timer on client socket
        } catch (const std::system_error&) {
            continue;  // Client already disconnected before we could configure it; move to next client
        }

        // Register active FD and increment active_tasks_ atomically under mtx_ before submit()
        const int client_fd = client.fd();
        {
            std::lock_guard<std::mutex> lock(mtx_);
            if (stopped_.load()) {
                break;  // Guarantees stop() either sees client_fd in open_fds_ or we exit here
            }
            open_fds_.insert(client_fd);
            ++active_tasks_;
        }

        // std::function requires copyable captures; wrap move-only Socket on heap via shared_ptr
        auto sock = std::make_shared<Socket>(std::move(client));

        // Hand off connection to POOL thread pool; lambda captures 'this' and copies lightweight shared_ptr
        bool accepted = false;
        try {
            accepted = executor_.submit([this, sock]() {
                try {
                    serve_connection(sock);  // Run HTTP request/response loop on worker thread
                } catch (...) {
                    // Nothing may escape a pool thread (would call std::terminate)
                }
            });
        } catch (...) {
            accepted = false;  // submit() failed before running the task; 503 path below rolls back active_tasks_
        }

        // Backpressure: if POOL queue is full, send 503, untrack & close FD under mtx_, and notify
        if (!accepted) {
            send_service_unavailable(*sock);
            std::lock_guard<std::mutex> lock(mtx_);
            if (sock->fd() != -1) {
                open_fds_.erase(sock->fd());
            }
            {
                Socket closing = std::move(*sock);  // Destroyed immediately -> ::close(fd) runs inside mtx_
            }
            --active_tasks_;
            cv_.notify_all();                       // Keep lock held across notify_all() so ~Server() cannot destroy cv_ first
        }
    }
}

void Server::serve_connection(std::shared_ptr<Socket> sock) {
    // Take sole ownership of the Socket into a stack variable (*sock becomes fd_ = -1) so no
    // lingering std::shared_ptr copy can call ::close(fd) outside mtx_ when TaskGuard exits.
    Socket conn = std::move(*sock);
    TaskGuard guard{*this, conn};  // RAII guard: untracks FD, closes conn under mtx_, decrements active_tasks_

    std::string buffer;            // Accumulates incoming TCP bytes until a complete HTTP request arrives
    char chunk[4096];              // Temporary 4 KB stack buffer for each recv_some() syscall

    while (!stopped_.load()) {
        // Parse buffered bytes FIRST (handles pipelined requests already sitting in buffer)
        http::ParseResult parsed = http::parse_request(buffer, options_.limits);

        if (parsed.status == http::ParseStatus::complete) {
            http::Response response;
            try {
                response = handler_(parsed.request);  // Run APP handler to compute database response
            } catch (const std::exception& e) {
                response = http::Response::error(500, e.what());  // Turn standard exceptions into HTTP 500
            } catch (...) {
                response = http::Response::error(500, "internal server error");  // Catch any unknown throw
            }

            // Keep connection open only if client requested keep-alive AND server is not shutting down
            const bool keep = parsed.request.keep_alive() && !stopped_.load();
            try {
                send_all(conn, http::serialize(response, keep));  // Transmit full HTTP response to client
            } catch (const std::system_error&) {
                break;  // Client closed socket mid-response (EPIPE/ECONNRESET); exit loop cleanly
            }

            buffer.erase(0, parsed.consumed);  // Erase only this request; keep any pipelined bytes
            if (!keep) {
                break;  // Close connection if Connection: close or HTTP/1.0 without keep-alive
            }
            continue;  // Immediately check buffer for another pipelined request before calling recv_some()
        }

        if (parsed.status == http::ParseStatus::error) {
            try {
                http::Response err = http::Response::error(
                    parsed.error_status, parsed.error_message);  // Build 400/413/431 error from parser
                send_all(conn, http::serialize(err, false));     // Send error with Connection: close
            } catch (const std::system_error&) {
                // Ignore write errors if client already disconnected
            }
            break;  // Never reuse a TCP stream after a framing or syntax error
        }

        // ParseStatus::need_more -> wait for more bytes from the TCP stream
        std::size_t n = 0;
        try {
            n = recv_some(conn, chunk);  // Blocks until >= 1 byte arrives, EOF, or SO_RCVTIMEO expires
        } catch (const std::system_error&) {
            break;  // Idle timeout (EAGAIN), reset, or any other socket error: close this connection only
        }

        if (n == 0) {
            break;  // Peer closed connection cleanly (TCP FIN / EOF) or stop() called ::shutdown(SHUT_RD)
        }
        buffer.append(chunk, n);  // Append newly arrived bytes and loop back to parse_request()
    }
}

}