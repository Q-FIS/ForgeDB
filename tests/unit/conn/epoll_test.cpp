#include <gtest/gtest.h>    // TEST, EXPECT_*, ASSERT_*, FAIL
#include <sys/epoll.h>      // EPOLLIN

#include <array>            // std::array (fixed-size stack receive buffer)
#include <cerrno>           // EAGAIN, EWOULDBLOCK
#include <chrono>           // std::chrono::steady_clock, chrono_literals (ms)
#include <string_view>      // std::string_view (comparing received bytes without copying)
#include <system_error>     // std::system_error, std::errc
#include <thread>           // std::thread (testing cross-thread EventFd wakeup)

#include "forge/epoll.hpp"
#include "forge/socket.hpp"

using namespace forge;
using namespace std::chrono_literals;

// ============================================================================
// Test 1: set_nonblocking() + try_recv() behavior on empty vs. readable sockets
// ============================================================================
    // * Verify non-blocking empty behavior: Ensures try_recv() returns std::nullopt (not an exception) when no bytes have arrived yet, while blocking recv_some() throws EAGAIN / EWOULDBLOCK.
    // * Verify data arrival: Sends "ping" from the client, waits for EPOLLIN via Epoll so there is no packet-delivery race, and confirms try_recv() reads all 4 bytes cleanly.

TEST(EpollTest, NonBlockingSocketReturnsEagainAndTryRecvNulloptWhenEmpty) {
    // 1. Set up a loopback TCP connection and flip the accepted server socket to O_NONBLOCK.
    Socket listener = listen_tcp("127.0.0.1", 0);
    Socket client = connect_tcp("127.0.0.1", local_port(listener));
    Socket accepted = accept_client(listener);
    set_nonblocking(accepted);

    std::array<char, 64> buf{};

    // 2. Empty receive buffer: try_recv() must return std::nullopt instead of blocking or throwing.
    EXPECT_FALSE(try_recv(accepted, buf).has_value());

    // 3. Contrast with blocking helper: recv_some() throws std::system_error with EAGAIN / EWOULDBLOCK on a non-blocking empty socket.
    try {
        (void)recv_some(accepted, buf);
        FAIL() << "Expected recv_some on empty non-blocking socket to throw";
    } catch (const std::system_error& e) {
        EXPECT_TRUE(e.code() == std::errc::resource_unavailable_try_again ||
                    e.code() == std::errc::operation_would_block);
    }

    // 4. Send payload from client and wait with Epoll until the kernel delivers the packet to `accepted`.
    send_all(client, "ping");
    Epoll ep;
    ep.add(accepted.fd(), EPOLLIN, 42);
    auto ready = ep.wait(500ms);
    ASSERT_EQ(ready.size(), 1u);
    EXPECT_EQ(ready[0].second, 42u);

    // 5. Read the arrived bytes with try_recv() and verify exact count and contents.
    auto n = try_recv(accepted, buf);
    ASSERT_TRUE(n.has_value());
    EXPECT_EQ(*n, 4u);
    EXPECT_EQ(std::string_view(buf.data(), *n), "ping");
}


// ============================================================================
// Test 2: Epoll::wait() timeout, incoming connection detection, modify & remove
// ============================================================================
    // * Verify idle timeout: Confirms Epoll::wait(50ms) blocks for roughly 50 ms and returns an empty vector when no events occur.
    // * Verify connection readiness & tag preservation: Connects a client and checks that EPOLLIN fires with the exact 64-bit tag passed to add().
    // * Verify modify() and remove(): Updates the tag via modify() (confirming level-triggered re-fire) and unregisters the fd via remove().

TEST(EpollTest, WaitTimesOutWhenIdleAndDetectsIncomingConnection) {
    // 1. Create a non-blocking listening socket and register it with Epoll using tag 999.
    Socket listener = listen_tcp("127.0.0.1", 0);
    set_nonblocking(listener);

    Epoll ep;
    constexpr std::uint64_t kListenTag = 999;
    ep.add(listener.fd(), EPOLLIN, kListenTag);

    // 2. Idle wait: nothing has connected yet, so wait(50ms) must return empty after ~50 ms (35 ms lower bound avoids OS timer jitter flakes).
    const auto t0 = std::chrono::steady_clock::now();
    auto empty_events = ep.wait(50ms);
    const auto elapsed = std::chrono::steady_clock::now() - t0;
    EXPECT_TRUE(empty_events.empty());
    EXPECT_GE(elapsed, 35ms);

    // 3. Connect a client: the unaccepted connection in the listen queue makes `listener` readable (EPOLLIN) with kListenTag.
    Socket client = connect_tcp("127.0.0.1", local_port(listener));
    auto events = ep.wait(500ms);
    ASSERT_EQ(events.size(), 1u);
    EXPECT_NE(events[0].first & EPOLLIN, 0u);
    EXPECT_EQ(events[0].second, kListenTag);

    // 4. Test modify(): because the connection hasn't been accepted yet, level-triggered EPOLLIN stays active and now reports the new tag (1001).
    ep.modify(listener.fd(), EPOLLIN, 1001);
    auto modified = ep.wait(50ms);
    ASSERT_EQ(modified.size(), 1u);
    EXPECT_EQ(modified[0].second, 1001u);

    // 5. Test remove(): unregistering the listener stops any further wakeups from it.
    ep.remove(listener.fd());
    EXPECT_TRUE(ep.wait(20ms).empty());
}


// ============================================================================
// Test 3: Cross-thread EventFd::notify() wakeup and EventFd::drain() reset
// ============================================================================
    // * Verify cross-thread wakeup: Spawns a background thread that calls wakeup.notify() after 30 ms, waking Epoll::wait(2000ms) immediately instead of waiting the full 2 seconds.
    // * Verify drain() reset: Calls wakeup.drain() to reset the kernel counter back to 0 and confirms level-triggered EPOLLIN stops firing.

TEST(EpollTest, EventFdNotifyFromAnotherThreadWakesWait) {
    // 1. Register the EventFd in Epoll so notify() wakes the sleeping event loop.
    Epoll ep;
    EventFd wakeup;
    constexpr std::uint64_t kWakeTag = 77;
    ep.add(wakeup.fd(), EPOLLIN, kWakeTag);

    // 2. Spawn a worker thread that rings the EventFd doorbell after 30 ms.
    std::thread notifier([&] {
        std::this_thread::sleep_for(30ms);
        wakeup.notify();
    });

    // 3. Sleep in Epoll::wait(2000ms) and verify we wake up right after notify() (< 1000ms) with kWakeTag.
    const auto t0 = std::chrono::steady_clock::now();
    auto events = ep.wait(2000ms);
    const auto elapsed = std::chrono::steady_clock::now() - t0;
    notifier.join();

    ASSERT_EQ(events.size(), 1u);
    EXPECT_NE(events[0].first & EPOLLIN, 0u);
    EXPECT_EQ(events[0].second, kWakeTag);
    EXPECT_LT(elapsed, 1000ms);

    // 4. Drain the counter back to 0: level-triggered EPOLLIN must now turn off so subsequent waits stay quiet.
    wakeup.drain();
    EXPECT_TRUE(ep.wait(20ms).empty());
}