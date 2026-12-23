// RAII wrappers for Linux epoll and eventfd (component CONN; issues CONN-4, CONN-5)
#pragma once

#include <chrono>   // std::chrono::milliseconds (for Epoll::wait timeout)
#include <cstdint>  // std::uint32_t, std::uint64_t (event bitmasks and 64-bit tags)
#include <utility>  // std::pair (returned ready events + tags)
#include <vector>   // std::vector (batch of ready events from Epoll::wait)

namespace forge {

/// Owns one Linux epoll file descriptor and closes it in the destructor (RAII).
/// Move-only: two owners would close the same epoll fd twice.
class Epoll {
public:
    Epoll();                                 // creates epoll instance via epoll_create1(EPOLL_CLOEXEC)
    ~Epoll();                                // closes fd_, if valid
    Epoll(const Epoll&) = delete;
    Epoll& operator=(const Epoll&) = delete;
    Epoll(Epoll&& other) noexcept;           // steals other's fd_; other becomes empty (-1)
    Epoll& operator=(Epoll&& other) noexcept;

    int fd() const noexcept { return fd_; }

    /// Registers `fd` in the epoll interest tree to watch `events` (e.g., EPOLLIN),
    /// attaching an opaque 64-bit `tag` returned later by wait().
    void add(int fd, std::uint32_t events, std::uint64_t tag);

    /// Updates the watched `events` mask and `tag` for an already-registered `fd`.
    void modify(int fd, std::uint32_t events, std::uint64_t tag);

    /// Removes `fd` from the epoll interest tree (call before closing `fd`).
    void remove(int fd);

    /// Sleeps up to `timeout` (-1 ms = wait forever, 0 ms = poll immediately).
    /// Returns a list of ready (events, tag) pairs; retries automatically on EINTR.
    std::vector<std::pair<std::uint32_t, std::uint64_t>> wait(std::chrono::milliseconds timeout);

private:
    int fd_{-1};
};

/// Owns one Linux eventfd descriptor used as a lightweight cross-thread doorbell (RAII).
/// Move-only: avoids double-closing the underlying kernel counter fd.
class EventFd {
public:
    EventFd();                               // creates non-blocking eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)
    ~EventFd();                              // closes fd_, if valid
    EventFd(const EventFd&) = delete;
    EventFd& operator=(const EventFd&) = delete;
    EventFd(EventFd&& other) noexcept;       // steals other's fd_; other becomes empty (-1)
    EventFd& operator=(EventFd&& other) noexcept;

    int fd() const noexcept { return fd_; }

    /// Adds 1 to the kernel counter so a thread sleeping in Epoll::wait() wakes up.
    void notify();

    /// Reads and resets the kernel counter back to 0 after EPOLLIN fires.
    void drain();

private:
    int fd_{-1};
};

}