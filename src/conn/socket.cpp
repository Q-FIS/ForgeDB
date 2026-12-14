#include "forge/socket.hpp"
#include "forge/check.hpp"

#include <utility>      // for std::exchange
#include <unistd.h>     // ::close
#include <arpa/inet.h>  // ::inet_pton
#include <netinet/in.h> // sockaddr_in
#include <sys/socket.h> // ::socket, ::bind::, ::listen, AF_INET, etc...
#include <stdexcept>    // standard exceptions
#include <string>
#include <cerrno>       // errno, EINTR
#include <memory>       // std::unique_ptr (for RAII cleanup of getaddrinfo)
#include <netdb.h>      // addrinfo, ::getaddrinfo, ::freeaddrinfo, ::gai_strerror
#include <string_view>  // Provides std::string_view, a lightweight, read-only view pairing a const char* pointer and byte length without copying strings.
#include <span>         // rovides std::span<char>, a lightweight, writable view pairing a char* buffer pointer and its capacity so pointer and size can never get out of sync.
#include <fcntl.h>      // ::fcntl, F_GETFL, F_SETFL, O_NONBLOCK
#include <optional>     // std::optional, std::nullopt

// Did not included iostream, since it has lot of libraries which are unnesessary for our program.

namespace forge {


// Constructor
Socket::Socket(int fd) noexcept : fd_(fd) {}


// Destructor, this closes the descriptor when there is an open socket
Socket::~Socket() {
    if (fd_ != -1) {
        ::close(fd_);
    }
}


// Move constructor
    // Simpler way then std::exchange is ->
    // Socket::Socket(Socket&& other) noexcept : fd_(other.fd_) {
    //     other.fd_ = -1;
    // }

    // Used so that its easier to read during pr, and also it does other's fd_ as -1 (more safe)

Socket::Socket(Socket&& other) noexcept
    : fd_(std::exchange(other.fd_, -1)) {}


// Move assignment
    // Here we returned Socket&, because we want it to be an rvalue, from which other programs can stole its resources. 
    // Returning Socket& (an lvalue reference) keeps this object treated as a named variable, preventing other C++ functions from silently stealing its fd_ without std::move().

    // We use this != &other, because if it would have not been there then  calling something like 's = std::move(s)' would corrupt the data.

    // 'return *this' will return the Socket itself and it will be returned by reference.

Socket& Socket::operator=(Socket&& other) noexcept {
    if (this != &other) {
        if (fd_ != -1) {
            ::close(fd_);
        }
        fd_ = std::exchange(other.fd_, -1);
    }
    return *this;
}


// socket + SO_REUSEADDR + bind + listen
    // * Prepare the address: Zero-initializes sockaddr_in, converts the port to network byte order (htons), and parses the IPv4 host string into binary (::inet_pton).
    // * Create & guard the socket: Opens an IPv4 TCP socket (::socket) and immediately wraps the descriptor in forge::Socket so any subsequent failure auto-closes it.
    // * Allow fast restarts: Enables SO_REUSEADDR via ::setsockopt so old TIME_WAIT sockets don't block re-binding the port.
    // * Bind & open the queue: Claims the IP and port (::bind) and switches the socket to passive listening mode (::listen).
    // * Transfer ownership: Moves the active listening Socket out to the caller (return sock).

Socket listen_tcp(const std::string& host, std::uint16_t port, int backlog) {
    // 1. Zero-initialize an IPv4 address struct so unused padding bytes are all 0.
    sockaddr_in addr{};
    addr.sin_family = AF_INET;      // Use IPv4
    addr.sin_port = htons(port);    // Convert port from CPU byte order to network byte order (Big-Endian)

    // 2. Parse the text IP (e.g., "127.0.0.1") into binary form inside addr.sin_addr.inet_pton returns 1 on success, 0 on bad IP format (without setting errno), or -1 on bad family.
    if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) {
        throw std::invalid_argument("Invalid IPv4 address: " + host);
    }

    // 3. Ask Linux for an IPv4 TCP socket (SOCK_STREAM).
    // forge::check throws std::system_error if ::socket() returns -1.
    // Wrapping the raw fd in Socket immediately ensures ::close() runs automatically even if setsockopt, bind, or listen throws an exception below.
    Socket sock(forge::check(::socket(AF_INET, SOCK_STREAM, 0), "socket"));

    // 4. Allow immediate port reuse on server restart so old TIME_WAIT connections do not block bind().
    int opt = 1;
    forge::check(
        ::setsockopt(sock.fd(), SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)),
        "setsockopt"
    );

    // 5. Claim the IP address and port on this machine.
    // POSIX ::bind() expects a generic sockaddr*, so we cast &addr and pass sizeof(addr).
    forge::check(
        ::bind(sock.fd(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)),
        "bind"
    );

    // 6. Switch the socket from passive to listening mode so clients can connect.
    // 'backlog' sets the max queue length of pending connections waiting for accept().
    forge::check(::listen(sock.fd(), backlog), "listen");

    return sock;
}


// getsockname + ntohs
    // * Prepare output buffer: Zero-initializes sockaddr_in and sets socklen_t len = sizeof(addr) so the kernel knows the buffer capacity.
    // * Query the kernel: Calls ::getsockname() to ask Linux which IP and port are actually bound to socket.fd() (essential when port 0 was passed to listen_tcp).
    // * Convert byte order: Uses ntohs() to convert sin_port from network byte order (Big-Endian) back to a normal host std::uint16_t.

std::uint16_t local_port(const Socket& socket) {
    // 1. Zero-initialize an IPv4 address struct where Linux will write the socket's bound address info.
    sockaddr_in addr{};

    // 2. 'len' is an in-out parameter: we must pass the buffer's size in so ::getsockname() knows how many bytes it can safely write.
    socklen_t len = sizeof(addr);

    // 3. Ask the kernel for the actual local address and port assigned to this socket.
    // forge::check throws std::system_error if ::getsockname() returns -1.
    forge::check(
        ::getsockname(socket.fd(), reinterpret_cast<sockaddr*>(&addr), &len),
        "getsockname"
    );

    // 4. Convert the 16-bit port from network byte order (Big-Endian) back to host CPU byte order and return it.
    return ntohs(addr.sin_port);
}


// Waits for the next client (accept). Retries on EINTR.
    // * Wait for client: Calls ::accept(listener.fd(), nullptr, nullptr) in a loop, ignoring client IP/port info.
    // * Handle OS signals: If ::accept() returns -1 with errno == EINTR (signal interruption), retries automatically.
    // * Wrap & return: Throws via forge::check() on real errors, or wraps the new client_fd in forge::Socket so it auto-closes.

Socket accept_client(const Socket& listener) {
    while (true) {
        // 1. Block until a client arrives in the listen queue; nullptr skips recording the client's IP/port.
        int client_fd = ::accept(listener.fd(), nullptr, nullptr);

        // 2. Success: wrap the brand-new client descriptor in a Socket so it cannot leak, and return it.
        if (client_fd >= 0) {
            return Socket(client_fd);
        }

        // 3. False alarm: an OS signal interrupted the waiting syscall; loop and wait again.
        if (errno == EINTR) {
            continue;
        }

        // 4. Real error: forge::check throws std::system_error with the errno message.
        return Socket(forge::check(client_fd, "accept"));
    }
}


// Connects to host:port over IPv4
    // * Resolve host: Uses ::getaddrinfo() with AF_INET and SOCK_STREAM so both numeric IPs ("127.0.0.1") and names ("localhost") work.
    // * Guard heap memory: Wraps the returned linked list in std::unique_ptr with &::freeaddrinfo so memory is freed on every exit path.
    // * Try candidates: Walks each resolved address, opens a Socket, and calls ::connect(), returning the first connection that succeeds.

Socket connect_tcp(const std::string& host, std::uint16_t port) {
    // 1. Filter getaddrinfo results to IPv4 (matching listen_tcp) and TCP stream sockets.
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    // 2. Resolve hostname/IP and port string into a linked list of candidate socket addresses.
    addrinfo* raw_res = nullptr;
    const std::string port_str = std::to_string(port);
    int rc = ::getaddrinfo(host.c_str(), port_str.c_str(), &hints, &raw_res);

    // getaddrinfo returns its own error codes (not errno), so format with ::gai_strerror.
    if (rc != 0) {
        throw std::runtime_error(::gai_strerror(rc));
    }

    // 3. RAII guard: guarantees ::freeaddrinfo(raw_res) runs automatically even if ::connect() throws.
    std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)> res(raw_res, &::freeaddrinfo);

    // 4. Walk the linked list of resolved addresses and connect to the first one that succeeds.
        //A single hostname (like localhost or a server domain) can map to multiple IP addresses.
        // ::getaddrinfo() returns all matching candidates as a linked list of addrinfo structs
            // Each node holds one candidate IP/port (ai_addr) and a pointer to the next candidate (ai_next).
            // The for loop walks p = p->ai_next so if the first IP refuses the connection, connect_tcp automatically tries the next IP before giving up.

    int last_errno = ECONNREFUSED;
    for (addrinfo* p = res.get(); p != nullptr; p = p->ai_next) {
        Socket sock(forge::check(::socket(p->ai_family, p->ai_socktype, p->ai_protocol), "socket"));

        if (::connect(sock.fd(), p->ai_addr, p->ai_addrlen) == 0) {
            return sock;
        }

        // Save the failure reason and try the next candidate address if one exists.
        last_errno = errno;
    }

    // 5. Every candidate address failed; throw the last OS connection error.
    throw std::system_error(last_errno, std::generic_category(), "connect");
}


// send loop + partial writes + MSG_NOSIGNAL + EINTR retry
    // * Loop until complete: TCP ::send() can accept fewer bytes than requested (partial write), so loop until all data.size() bytes are sent.
    // * Prevent SIGPIPE crash: Passes MSG_NOSIGNAL so writing to a closed peer returns EPIPE instead of killing the server process.
    // * Handle OS signals: Retries automatically on EINTR and throws std::system_error via forge::check() on real errors.

void send_all(const Socket& socket, std::string_view data) {
    // 1. Track how many bytes have been handed off to the kernel so far.
    std::size_t total_sent = 0;

    // 2. Keep sending until every byte in the string_view is accepted by the kernel's TCP send buffer.
    while (total_sent < data.size()) {
        // data.data() is already a const char*, so pointer arithmetic (+ total_sent) works directly without static_cast.
        // MSG_NOSIGNAL prevents Linux from raising SIGPIPE (which terminates the process) if the peer disconnected.
        ssize_t sent = ::send(
            socket.fd(),
            data.data() + total_sent,
            data.size() - total_sent,
            MSG_NOSIGNAL
        );

        // 3. Advance the offset by however many bytes the kernel actually accepted in this call.
        if (sent > 0) {
            total_sent += static_cast<std::size_t>(sent);
            continue;
        }

        // 4. False alarm: an OS signal interrupted ::send() before any bytes went out; retry.
        if (sent < 0 && errno == EINTR) {
            continue;
        }

        // 5. Real error (e.g., EPIPE or ECONNRESET): forge::check throws std::system_error.
        forge::check(sent, "send");
    }
}


// recv single chunk + EOF handling + EINTR retry
    // * Read available bytes: Calls ::recv() to read up to buffer.size() bytes currently waiting in the kernel buffer.
    // * Handle clean disconnect: Returns 0 when the peer closes the connection (EOF), which is normal and not an error.
    // * Handle OS signals: Retries automatically on EINTR and throws std::system_error via forge::check() on real errors.

std::size_t recv_some(const Socket& socket, std::span<char> buffer) {
    while (true) {
        // 1. Read up to buffer.size() bytes directly into buffer.data(); blocks if no data has arrived yet.
        ssize_t received = ::recv(socket.fd(), buffer.data(), buffer.size(), 0);

        // 2. Success (received > 0) or clean peer disconnect / EOF (received == 0).
        if (received >= 0) {
            return static_cast<std::size_t>(received);
        }

        // 3. False alarm: interrupted by an OS signal before reading anything; retry.
        if (errno == EINTR) {
            continue;
        }

        // 4. Real error: forge::check throws std::system_error with the errno message.
        forge::check(received, "recv");
    }
}


// fcntl(F_GETFL) + fcntl(F_SETFL, flags | O_NONBLOCK)
    // * Read existing flags: Queries the socket's current file status flags via F_GETFL so we don't accidentally overwrite other active flags.
    // * Enable non-blocking mode: Sets the O_NONBLOCK bit via F_SETFL so syscalls (accept, recv, send) return immediately with EAGAIN instead of sleeping when not ready.

void set_nonblocking(const Socket& socket) {
    // 1. Fetch the current file status flags stored on the kernel's open file description.
    int flags = forge::check(::fcntl(socket.fd(), F_GETFL, 0), "fcntl(F_GETFL)");

    // 2. Bitwise-OR O_NONBLOCK into the existing flags and write them back; throws std::system_error if fcntl fails.
    forge::check(::fcntl(socket.fd(), F_SETFL, flags | O_NONBLOCK), "fcntl(F_SETFL)");
}


// Non-blocking recv + EAGAIN/EWOULDBLOCK handling + EOF + EINTR retry
    // * Read without blocking: Calls ::recv() on a non-blocking socket to drain bytes currently sitting in the kernel receive buffer.
    // * Distinguish empty buffer from EOF: Returns > 0 when bytes were read, 0 when the peer closed the connection (TCP FIN), and std::nullopt when no bytes are ready yet (EAGAIN / EWOULDBLOCK).
    // * Handle signals and errors: Retries automatically on EINTR and throws std::system_error via forge::check() only on genuine socket failures.

std::optional<std::size_t> try_recv(const Socket& socket, std::span<char> buffer) {
    while (true) {
        // 1. Attempt to read up to buffer.size() bytes immediately without putting the thread to sleep.
        ssize_t received = ::recv(socket.fd(), buffer.data(), buffer.size(), 0);

        // 2. Success: returns > 0 (bytes copied into buffer) or 0 (clean peer disconnect / EOF).
        if (received >= 0) {
            return static_cast<std::size_t>(received);
        }

        // 3. False alarm: an OS signal interrupted ::recv() before any bytes were read; retry immediately.
        if (errno == EINTR) {
            continue;
        }

        // 4. Normal non-blocking outcome: receive buffer is currently empty; return std::nullopt so the event loop waits for the next EPOLLIN.
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return std::nullopt;
        }

        // 5. Real network error (e.g., ECONNRESET): forge::check throws std::system_error with the errno details.
        forge::check(received, "recv");
    }
}

}