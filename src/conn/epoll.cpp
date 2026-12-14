#include "forge/epoll.hpp"
#include "forge/check.hpp"

#include <sys/epoll.h>    // ::epoll_create1, ::epoll_ctl, ::epoll_wait, epoll_event, EPOLL_CLOEXEC
#include <sys/eventfd.h>  // ::eventfd, EFD_NONBLOCK, EFD_CLOEXEC
#include <unistd.h>       // ::close, ::read, ::write

#include <array>          // std::array (stack buffer for epoll_wait output events)
#include <cerrno>         // errno, EINTR, EAGAIN, EWOULDBLOCK
#include <cstddef>        // std::size_t
#include <utility>        // std::exchange

namespace forge {

// ============================================================================
// Epoll
// ============================================================================

// Constructor: allocates an in-kernel epoll instance
    // * Create epoll fd: Calls ::epoll_create1(EPOLL_CLOEXEC) so the kernel creates a new red-black interest tree and ready list.
    // * Prevent fd leaks on exec: EPOLL_CLOEXEC closes this fd automatically if the process ever spawns a child via exec().
    // * Guard errors: forge::check throws std::system_error if ::epoll_create1() returns -1.

Epoll::Epoll()
    : fd_(forge::check(::epoll_create1(EPOLL_CLOEXEC), "epoll_create1")) {}


// Destructor: closes the epoll file descriptor if this object still owns one
Epoll::~Epoll() {
    if (fd_ != -1) {
        ::close(fd_);
    }
}


// Move constructor
    // * Transfer ownership: Steals other.fd_ and sets other.fd_ to -1 via std::exchange so other's destructor won't close our fd.

Epoll::Epoll(Epoll&& other) noexcept
    : fd_(std::exchange(other.fd_, -1)) {}


// Move assignment
    // * Guard self-assignment: Checks (this != &other) so doing `ep = std::move(ep)` doesn't close our own fd.
    // * Clean up & steal: Closes any existing fd_ we already own before taking other.fd_ and resetting other.fd_ to -1.

Epoll& Epoll::operator=(Epoll&& other) noexcept {
    if (this != &other) {
        if (fd_ != -1) {
            ::close(fd_);
        }
        fd_ = std::exchange(other.fd_, -1);
    }
    return *this;
}


// epoll_ctl(EPOLL_CTL_ADD): start watching a file descriptor
    // * Pack event struct: Zero-initializes epoll_event, sets the watched event bitmask (e.g., EPOLLIN), and stores the 64-bit tag.
    // * Register with kernel: Inserts `fd` into this epoll instance's red-black interest tree; throws on failure.

void Epoll::add(int fd, std::uint32_t events, std::uint64_t tag) {
    // 1. Zero-initialize epoll_event so no uninitialized union bytes leak to the kernel.
    epoll_event ev{};
    ev.events = events;
    ev.data.u64 = tag;  // Store an integer ID instead of a raw pointer so stale events can never cause use-after-free.

    // 2. Ask the kernel to start monitoring `fd` and associate `ev` with it.
    forge::check(::epoll_ctl(fd_, EPOLL_CTL_ADD, fd, &ev), "epoll_ctl(ADD)");
}


// epoll_ctl(EPOLL_CTL_MOD): change watched events or tag on a registered fd
    // * Update interest mask: Replaces the existing event bitmask (e.g., adding EPOLLOUT when a response is ready to send) and tag.

void Epoll::modify(int fd, std::uint32_t events, std::uint64_t tag) {
    // 1. Build the updated epoll_event struct with the new event mask and tag.
    epoll_event ev{};
    ev.events = events;
    ev.data.u64 = tag;

    // 2. Tell the kernel to overwrite the registration settings for `fd`.
    forge::check(::epoll_ctl(fd_, EPOLL_CTL_MOD, fd, &ev), "epoll_ctl(MOD)");
}


// epoll_ctl(EPOLL_CTL_DEL): stop watching a file descriptor
    // * Unregister fd: Removes `fd` from the kernel's interest tree (should be called before closing `fd`).

void Epoll::remove(int fd) {
    // nullptr is valid for the event argument on Linux 2.6.9+ when deleting an fd.
    forge::check(::epoll_ctl(fd_, EPOLL_CTL_DEL, fd, nullptr), "epoll_ctl(DEL)");
}


// epoll_wait + EINTR retry + result packing
    // * Convert timeout: Translates negative durations to -1 (block indefinitely) or milliseconds as an int.
    // * Sleep until ready: Calls ::epoll_wait() into a stack buffer of 64 events, automatically retrying if interrupted by EINTR.
    // * Return ready pairs: Copies only the `ready` count of (events, tag) pairs into a std::vector for the caller.

std::vector<std::pair<std::uint32_t, std::uint64_t>> Epoll::wait(std::chrono::milliseconds timeout) {
    // 1. Convert std::chrono::milliseconds to the integer format ::epoll_wait() expects (-1 = wait forever).
    const int timeout_ms = (timeout.count() < 0) ? -1 : static_cast<int>(timeout.count());

    // 2. Stack-allocated buffer to receive up to 64 ready events per syscall without heap allocation.
    std::array<epoll_event, 64> events{};

    int ready = 0;
    while (true) {
        // 3. Sleep in the kernel until at least one watched fd is ready or timeout_ms expires.
        ready = ::epoll_wait(fd_, events.data(), static_cast<int>(events.size()), timeout_ms);

        // 4. Success: `ready` is > 0 (number of ready fds) or 0 (timeout expired with nothing ready).
        if (ready >= 0) {
            break;
        }

        // 5. False alarm: an OS signal interrupted ::epoll_wait(); loop and wait again.
        if (errno == EINTR) {
            continue;
        }

        // 6. Real error (e.g., EBADF or EINVAL): forge::check throws std::system_error.
        forge::check(ready, "epoll_wait");
    }

    // 7. Pack each ready event's bitmask and 64-bit tag into the return vector.
    std::vector<std::pair<std::uint32_t, std::uint64_t>> out;
    out.reserve(static_cast<std::size_t>(ready));
    for (int i = 0; i < ready; ++i) {
        const auto& ev = events[static_cast<std::size_t>(i)];
        const std::uint32_t ev_events = ev.events;
        const std::uint64_t ev_tag = ev.data.u64;
        out.emplace_back(ev_events, ev_tag);
    }
    return out;
}


// ============================================================================
// EventFd
// ============================================================================

// Constructor: allocates a non-blocking kernel counter file descriptor
    // * Initial value 0: Counter starts at 0 (not readable / silent in epoll).
    // * Non-blocking + close-on-exec: EFD_NONBLOCK lets drain() loop until EAGAIN; EFD_CLOEXEC prevents leaking to child processes.

EventFd::EventFd()
    : fd_(forge::check(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC), "eventfd")) {}


// Destructor: closes the eventfd descriptor if valid
EventFd::~EventFd() {
    if (fd_ != -1) {
        ::close(fd_);
    }
}


// Move constructor: transfers ownership of fd_ and leaves other empty (-1)
EventFd::EventFd(EventFd&& other) noexcept
    : fd_(std::exchange(other.fd_, -1)) {}


// Move assignment: closes current fd_ if owned, then steals other.fd_
EventFd& EventFd::operator=(EventFd&& other) noexcept {
    if (this != &other) {
        if (fd_ != -1) {
            ::close(fd_);
        }
        fd_ = std::exchange(other.fd_, -1);
    }
    return *this;
}


// notify(): rings the cross-thread doorbell by adding 1 to the kernel counter
    // * Write 8-byte uint64_t: ::write() atomically adds `inc` (1) to the kernel's internal counter.
    // * Wakes epoll_wait(): Because counter > 0, Linux marks this fd readable (EPOLLIN) immediately.
    // * Handle signals: Retries on EINTR and throws via forge::check() on real errors.

void EventFd::notify() {
    // 1. eventfd strictly requires writing an 8-byte unsigned 64-bit integer.
    const std::uint64_t inc = 1;

    while (true) {
        // 2. Atomically increment the kernel counter; multiple threads calling notify() sum safely.
        ssize_t written = ::write(fd_, &inc, sizeof(inc));

        // 3. Success: all 8 bytes written and counter incremented.
        if (written == static_cast<ssize_t>(sizeof(inc))) {
            return;
        }

        // 4. False alarm: interrupted by an OS signal; retry.
        if (written < 0 && errno == EINTR) {
            continue;
        }

        // 5. Real error: throw std::system_error.
        forge::check(written, "eventfd write");
    }
}


// drain(): resets the kernel counter back to 0 after EPOLLIN wakes up
    // * Consume accumulated count: ::read() copies the current 8-byte sum and resets the kernel counter to 0.
    // * Loop until EAGAIN: Drains cleanly until the counter is confirmed 0 so level-triggered EPOLLIN stops firing.
    // * Handle signals & errors: Retries on EINTR and throws via forge::check() on real errors.

void EventFd::drain() {
    std::uint64_t count = 0;

    while (true) {
        // 1. Read the accumulated counter value and reset it to 0 in the kernel.
        ssize_t n = ::read(fd_, &count, sizeof(count));

        // 2. Drained a non-zero count; loop once more to hit EAGAIN and confirm counter == 0.
        if (n == static_cast<ssize_t>(sizeof(count))) {
            continue;
        }

        // 3. False alarm: interrupted by an OS signal; retry.
        if (n < 0 && errno == EINTR) {
            continue;
        }

        // 4. Normal exit: counter is now 0 (empty), so non-blocking ::read() returns EAGAIN.
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return;
        }

        // 5. Real error: throw std::system_error.
        forge::check(n, "eventfd read");
    }
}

}