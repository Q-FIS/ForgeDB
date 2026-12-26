
#include "forge/security.hpp"

#include <cerrno>
#include <cstring>
#include <grp.h>
#include <memory>
#include <gtest/gtest.h>
#include <pwd.h>
#include <stdexcept>
#include <string>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <type_traits>
#include <unistd.h>
#include <vector>
#include <seccomp.h>

#include <atomic>
#include <thread>
#include <sys/ptrace.h>
#include <sys/syscall.h>

namespace {

struct SeccompDeleter {
    void operator()(scmp_filter_ctx context) const noexcept {
        if (context != nullptr) {
            seccomp_release(context);
        }
    }
};

using SeccompContext = std::unique_ptr<
    std::remove_pointer_t<scmp_filter_ctx>,
    SeccompDeleter
>;

void add_syscall_rule(scmp_filter_ctx context, int syscall_number) {
    const int result = seccomp_rule_add(
        context,
        SCMP_ACT_ALLOW,
        syscall_number,
        0
    );

    if (result < 0) {
        throw std::runtime_error(
            "SEC: failed to add seccomp syscall rule: " +
            std::string(strerror(-result))
        );
    }
}

SeccompContext create_seccomp_context() {
    scmp_filter_ctx raw_context = seccomp_init(SCMP_ACT_KILL_PROCESS);

    if (raw_context == nullptr) {
        throw std::runtime_error(
            "SEC: failed to initialize seccomp filter"
        );
    }

    return SeccompContext(raw_context);
}

} // namespace

namespace forge {

// -----------------------------------------------------------------------------
// Drop root privileges to a specified user.
// Required order: setgroups -> setgid -> setuid.
// -----------------------------------------------------------------------------

void drop_privileges(const std::string& username) {
    if (username.empty()) {
        throw std::invalid_argument(
            "SEC: username cannot be empty"
        );
    }

    if (geteuid() != 0) {
        throw std::runtime_error(
            "SEC: privilege dropping requires root privileges"
        );
    }

    passwd user_entry{};
    passwd* user_result = nullptr;

    std::vector<char> buffer(16384);

    const int lookup_result = getpwnam_r(
        username.c_str(),
        &user_entry,
        buffer.data(),
        buffer.size(),
        &user_result
    );

    if (lookup_result != 0) {
        throw std::runtime_error(
            "SEC: failed to look up user: " +
            std::string(strerror(lookup_result))
        );
    }

    if (user_result == nullptr) {
        throw std::runtime_error(
            "SEC: requested user does not exist: " + username
        );
    }

    if (user_entry.pw_uid == 0) {
        throw std::runtime_error(
            "SEC: refusing to drop privileges to root"
        );
    }

    const gid_t target_gid = user_entry.pw_gid;
    const uid_t target_uid = user_entry.pw_uid;

    // Retrieve supplementary groups for the target user.
    int group_count = 16;
    std::vector<gid_t> groups(
        static_cast<std::size_t>(group_count)
    );

    int group_result = getgrouplist(
        username.c_str(),
        target_gid,
        groups.data(),
        &group_count
    );

    if (group_result < 0) {
        if (group_count <= 0) {
            throw std::runtime_error(
                "SEC: failed to determine supplementary groups"
            );
        }

        groups.resize(static_cast<std::size_t>(group_count));

        group_result = getgrouplist(
            username.c_str(),
            target_gid,
            groups.data(),
            &group_count
        );

        if (group_result < 0) {
            throw std::runtime_error(
                "SEC: failed to retrieve supplementary groups"
            );
        }
    }

    groups.resize(static_cast<std::size_t>(group_count));

    // Drop supplementary groups first.
    if (setgroups(groups.size(), groups.data()) != 0) {
        throw std::runtime_error(
            "SEC: setgroups failed: " +
            std::string(strerror(errno))
        );
    }

    // Drop the primary group.
    if (setgid(target_gid) != 0) {
        throw std::runtime_error(
            "SEC: setgid failed: " +
            std::string(strerror(errno))
        );
    }

    // Drop the user identity last.
    if (setuid(target_uid) != 0) {
        throw std::runtime_error(
            "SEC: setuid failed: " +
            std::string(strerror(errno))
        );
    }

    // Verify that privileges were actually dropped.
    if (getuid() != target_uid ||
        geteuid() != target_uid ||
        getgid() != target_gid ||
        getegid() != target_gid) {
        throw std::runtime_error(
            "SEC: privilege drop verification failed"
        );
    }
}

// -----------------------------------------------------------------------------
// Configure process resource limits.
// NOFILE soft limit is raised to its hard limit.
// Core dumps are disabled.
// -----------------------------------------------------------------------------

void configure_resource_limits() {
    struct rlimit nofile_limit {};

    if (getrlimit(RLIMIT_NOFILE, &nofile_limit) != 0) {
        throw std::runtime_error(
            "SEC: getrlimit(RLIMIT_NOFILE) failed: " +
            std::string(strerror(errno))
        );
    }

    nofile_limit.rlim_cur = nofile_limit.rlim_max;

    if (setrlimit(RLIMIT_NOFILE, &nofile_limit) != 0) {
        throw std::runtime_error(
            "SEC: setrlimit(RLIMIT_NOFILE) failed: " +
            std::string(strerror(errno))
        );
    }

    struct rlimit core_limit {};
    core_limit.rlim_cur = 0;
    core_limit.rlim_max = 0;

    if (setrlimit(RLIMIT_CORE, &core_limit) != 0) {
        throw std::runtime_error(
            "SEC: setrlimit(RLIMIT_CORE) failed: " +
            std::string(strerror(errno))
        );
    }
}

// -----------------------------------------------------------------------------
// Prevent privilege escalation through exec or other mechanisms.
// Call before creating worker threads so they inherit this setting.
// -----------------------------------------------------------------------------

void enable_no_new_privileges() {
    const int current_state = prctl(
        PR_GET_NO_NEW_PRIVS,
        0,
        0,
        0,
        0
    );

    if (current_state < 0) {
        throw std::runtime_error(
            "SEC: PR_GET_NO_NEW_PRIVS failed: " +
            std::string(strerror(errno))
        );
    }

    if (current_state == 1) {
        return;
    }

    if (prctl(
            PR_SET_NO_NEW_PRIVS,
            1,
            0,
            0,
            0
        ) != 0) {
        throw std::runtime_error(
            "SEC: PR_SET_NO_NEW_PRIVS failed: " +
            std::string(strerror(errno))
        );
    }

    const int verified_state = prctl(
        PR_GET_NO_NEW_PRIVS,
        0,
        0,
        0,
        0
    );

    if (verified_state != 1) {
        throw std::runtime_error(
            "SEC: no_new_privs verification failed"
        );
    }
}

// -----------------------------------------------------------------------------
// Install the production seccomp syscall allowlist.
//
// Default action: kill the process.
// Only explicitly allowed syscalls can execute.
//
// Call after required startup operations.
// TSYNC synchronizes the filter across existing process threads.
// -----------------------------------------------------------------------------

void install_seccomp_filter() {
    enable_no_new_privileges();

    SeccompContext context = create_seccomp_context();

    const int allowed_syscalls[] = {
        // Basic file descriptor and process I/O.
        SCMP_SYS(read),
        SCMP_SYS(write),
        SCMP_SYS(close),

        // Process termination.
        SCMP_SYS(exit),
        SCMP_SYS(exit_group),

        // Process and thread identification.
        SCMP_SYS(getpid),
        SCMP_SYS(gettid),
        SCMP_SYS(getppid),

        // Memory management.
        SCMP_SYS(brk),
        SCMP_SYS(mmap),
        SCMP_SYS(mprotect),
        SCMP_SYS(munmap),
        SCMP_SYS(mremap),
        SCMP_SYS(madvise),

        // File access and metadata.
        SCMP_SYS(openat),
        SCMP_SYS(newfstatat),
        SCMP_SYS(fstat),
        SCMP_SYS(lseek),
        SCMP_SYS(pread64),
        SCMP_SYS(pwrite64),
        SCMP_SYS(fcntl),
        SCMP_SYS(fsync),
        SCMP_SYS(fdatasync),
        SCMP_SYS(ftruncate),
        SCMP_SYS(getdents64),
        SCMP_SYS(access),
        SCMP_SYS(faccessat),
        SCMP_SYS(readlink),
        SCMP_SYS(readlinkat),

        // Signal handling.
        SCMP_SYS(rt_sigaction),
        SCMP_SYS(rt_sigprocmask),
        SCMP_SYS(rt_sigreturn),
        SCMP_SYS(sigaltstack),

        // Thread creation and synchronization.
        SCMP_SYS(clone),
        SCMP_SYS(set_tid_address),
        SCMP_SYS(set_robust_list),
        SCMP_SYS(futex),
        SCMP_SYS(rseq),
        SCMP_SYS(tgkill),

        // Time and scheduling.
        SCMP_SYS(clock_gettime),
        SCMP_SYS(clock_nanosleep),
        SCMP_SYS(nanosleep),
        SCMP_SYS(gettimeofday),
        SCMP_SYS(sched_yield),
        SCMP_SYS(sched_getaffinity),

        // Networking.
        SCMP_SYS(socket),
        SCMP_SYS(socketpair),
        SCMP_SYS(bind),
        SCMP_SYS(listen),
        SCMP_SYS(accept),
        SCMP_SYS(accept4),
        SCMP_SYS(connect),
        SCMP_SYS(shutdown),
        SCMP_SYS(getsockname),
        SCMP_SYS(getpeername),
        SCMP_SYS(setsockopt),
        SCMP_SYS(getsockopt),
        SCMP_SYS(sendto),
        SCMP_SYS(recvfrom),
        SCMP_SYS(sendmsg),
        SCMP_SYS(recvmsg),

        // Event polling.
        SCMP_SYS(epoll_create1),
        SCMP_SYS(epoll_ctl),
        SCMP_SYS(epoll_wait),
        SCMP_SYS(epoll_pwait),
        SCMP_SYS(poll),
        SCMP_SYS(ppoll),

        // Runtime and system information.
        SCMP_SYS(getrandom),
        SCMP_SYS(uname),
        SCMP_SYS(prlimit64),
        SCMP_SYS(arch_prctl),
        SCMP_SYS(restart_syscall),

        // Identity queries.
        SCMP_SYS(getuid),
        SCMP_SYS(geteuid),
        SCMP_SYS(getgid),
        SCMP_SYS(getegid)
    };

    // Add the explicitly allowed syscall rules.
    for (const int syscall_number : allowed_syscalls) {
        add_syscall_rule(
            context.get(),
            syscall_number
        );
    }

    // Synchronize the filter across all existing threads.
    const int tsync_result = seccomp_attr_set(
        context.get(),
        SCMP_FLTATR_CTL_TSYNC,
        1
    );

    if (tsync_result < 0) {
        throw std::runtime_error(
            "SEC: failed to enable seccomp thread synchronization: " +
            std::string(strerror(-tsync_result))
        );
    }

    // Load the filter into the kernel.
    const int result = seccomp_load(context.get());

    if (result < 0) {
        throw std::runtime_error(
            "SEC: failed to load seccomp filter: " +
            std::string(strerror(-result))
        );
    }
}

} // namespace forge


TEST(SandboxTest, ProductionFilterSynchronizesAcrossThreads)
{
    std::atomic<bool> ready{false};
    std::atomic<bool> finished{false};

    std::thread worker([&]() {
        ready.store(true);

        while (!finished.load()) {
            std::this_thread::yield();
        }
    });

    while (!ready.load()) {
        std::this_thread::yield();
    }

    const pid_t child = fork();

    if (child == 0) {
        try {
            forge::install_seccomp_filter();

            // This syscall is deliberately not in the allowlist.
            syscall(SYS_ptrace, PTRACE_TRACEME, 0, nullptr, nullptr);

            _exit(10);
        } catch (...) {
            _exit(11);
        }
    }

    if (child < 0) {
        finished.store(true);
        worker.join();
        FAIL() << "fork failed";
    }

    int status = 0;
    const pid_t result = waitpid(child, &status, 0);

    finished.store(true);
    worker.join();

    ASSERT_EQ(result, child);
    ASSERT_TRUE(WIFSIGNALED(status));
    EXPECT_EQ(WTERMSIG(status), SIGSYS);
}
