
#include "forge/security.hpp"

#include <cerrno>
#include <cstring>
#include <grp.h>
#include <memory>
#include <pwd.h>
#include <stdexcept>
#include <string>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <type_traits>
#include <sys/types.h>
#include <unistd.h>
#include <vector>

#include <seccomp.h>

namespace {

struct SeccompDeleter {
    void operator()(scmp_filter_ctx context) const noexcept {
        if (context != nullptr) {
            seccomp_release(context);
        }
    }
};

using SeccompContext =
    std::unique_ptr<
        std::remove_pointer_t<scmp_filter_ctx>,
        SeccompDeleter
    >;

void add_syscall_rule(
    scmp_filter_ctx context,
    int syscall_number
) {
    const int result = seccomp_rule_add(
        context,
        SCMP_ACT_ALLOW,
        syscall_number,
        0
    );

    if (result < 0) {
        throw std::runtime_error(
            "SEC: failed to add seccomp syscall rule: " +
            std::string(std::strerror(-result))
        );
    }
}

SeccompContext create_seccomp_context() {
    scmp_filter_ctx raw_context =
        seccomp_init(SCMP_ACT_KILL_PROCESS);

    if (raw_context == nullptr) {
        throw std::runtime_error(
            "SEC: failed to initialize seccomp filter"
        );
    }

    return SeccompContext(raw_context);
}

} // namespace

namespace forge {

void drop_privileges(const std::string& username) {

    if (username.empty()) {
        throw std::runtime_error(
            "SEC: username cannot be empty"
        );
    }

    if (geteuid() != 0) {
        throw std::runtime_error(
            "SEC: privilege dropping requires root privileges"
        );
    }

    struct passwd password_entry {};
    struct passwd* password_result = nullptr;

    std::vector<char> password_buffer(16384);

    const int lookup_result = getpwnam_r(
        username.c_str(),
        &password_entry,
        password_buffer.data(),
        password_buffer.size(),
        &password_result
    );

    if (lookup_result != 0) {
        throw std::runtime_error(
            "SEC: getpwnam_r failed: " +
            std::string(std::strerror(lookup_result))
        );
    }

    if (password_result == nullptr) {
        throw std::runtime_error(
            "SEC: target user does not exist: " + username
        );
    }

    const uid_t target_uid = password_entry.pw_uid;
    const gid_t target_gid = password_entry.pw_gid;

    if (target_uid == 0) {
        throw std::runtime_error(
            "SEC: refusing to drop privileges to root"
        );
    }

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

    if (group_result == -1) {
        if (group_count <= 0) {
            throw std::runtime_error(
                "SEC: could not determine supplementary groups"
            );
        }

        groups.resize(
            static_cast<std::size_t>(group_count)
        );

        group_result = getgrouplist(
            username.c_str(),
            target_gid,
            groups.data(),
            &group_count
        );
    }

    if (group_result == -1) {
        throw std::runtime_error(
            "SEC: could not retrieve supplementary groups"
        );
    }

    groups.resize(
        static_cast<std::size_t>(group_count)
    );

    // Required privilege-dropping order:
    // setgroups -> setgid -> setuid.

    if (setgroups(groups.size(), groups.data()) == -1) {
        throw std::runtime_error(
            "SEC: setgroups failed: " +
            std::string(std::strerror(errno))
        );
    }

    if (setgid(target_gid) == -1) {
        throw std::runtime_error(
            "SEC: setgid failed: " +
            std::string(std::strerror(errno))
        );
    }

    if (setuid(target_uid) == -1) {
        throw std::runtime_error(
            "SEC: setuid failed: " +
            std::string(std::strerror(errno))
        );
    }

    if (getuid() != target_uid ||
        geteuid() != target_uid) {
        throw std::runtime_error(
            "SEC: privilege dropping verification failed"
        );
    }

    if (getgid() != target_gid ||
        getegid() != target_gid) {
        throw std::runtime_error(
            "SEC: group dropping verification failed"
        );
    }
}

void configure_resource_limits() {

    struct rlimit nofile_limit {};

    if (getrlimit(RLIMIT_NOFILE, &nofile_limit) == -1) {
        throw std::runtime_error(
            "SEC: getrlimit(RLIMIT_NOFILE) failed: " +
            std::string(std::strerror(errno))
        );
    }

    nofile_limit.rlim_cur = nofile_limit.rlim_max;

    if (setrlimit(RLIMIT_NOFILE, &nofile_limit) == -1) {
        throw std::runtime_error(
            "SEC: setrlimit(RLIMIT_NOFILE) failed: " +
            std::string(std::strerror(errno))
        );
    }

    struct rlimit core_limit {};

    core_limit.rlim_cur = 0;
    core_limit.rlim_max = 0;

    if (setrlimit(RLIMIT_CORE, &core_limit) == -1) {
        throw std::runtime_error(
            "SEC: setrlimit(RLIMIT_CORE) failed: " +
            std::string(std::strerror(errno))
        );
    }
}

void enable_no_new_privileges() {

    const int current_state =
        prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0);

    if (current_state == -1) {
        throw std::runtime_error(
            "SEC: PR_GET_NO_NEW_PRIVS failed: " +
            std::string(std::strerror(errno))
        );
    }

    if (current_state == 1) {
        return;
    }

    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == -1) {
        throw std::runtime_error(
            "SEC: PR_SET_NO_NEW_PRIVS failed: " +
            std::string(std::strerror(errno))
        );
    }

    const int verified_state =
        prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0);

    if (verified_state != 1) {
        throw std::runtime_error(
            "SEC: failed to verify PR_SET_NO_NEW_PRIVS"
        );
    }
}


void install_seccomp_filter() {

    // Seccomp installation requires either CAP_SYS_ADMIN
    // or no_new_privs. We explicitly enable no_new_privs.
    enable_no_new_privileges();

    // Default action: terminate the process when a syscall
    // is not explicitly allowed.
    SeccompContext context = create_seccomp_context();

    // Provisional runtime allowlist.
    //
    // Finalize this list only after tracing the integrated
    // ForgeDB application and validating all components.
    const int allowed_syscalls[] = {

        // Basic process operations.
        SCMP_SYS(read),
        SCMP_SYS(write),
        SCMP_SYS(close),
        SCMP_SYS(exit),
        SCMP_SYS(exit_group),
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

        // File operations.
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

        // Signals.
        SCMP_SYS(rt_sigaction),
        SCMP_SYS(rt_sigprocmask),
        SCMP_SYS(rt_sigreturn),
        SCMP_SYS(sigaltstack),

        // Threading and synchronization.
        SCMP_SYS(clone),
        SCMP_SYS(set_tid_address),
        SCMP_SYS(set_robust_list),
        SCMP_SYS(futex),
        SCMP_SYS(rseq),
        SCMP_SYS(tgkill),

        // Time operations.
        SCMP_SYS(clock_gettime),
        SCMP_SYS(clock_nanosleep),
        SCMP_SYS(nanosleep),
        SCMP_SYS(gettimeofday),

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

        // Event handling.
        SCMP_SYS(epoll_create1),
        SCMP_SYS(epoll_ctl),
        SCMP_SYS(epoll_wait),
        SCMP_SYS(epoll_pwait),
        SCMP_SYS(poll),
        SCMP_SYS(ppoll),

        // Runtime support.
        SCMP_SYS(getrandom),
        SCMP_SYS(uname),
        SCMP_SYS(prlimit64),
        SCMP_SYS(arch_prctl),
        SCMP_SYS(restart_syscall),
        SCMP_SYS(sched_yield),
        SCMP_SYS(sched_getaffinity),
        SCMP_SYS(getuid),
        SCMP_SYS(geteuid),
        SCMP_SYS(getgid),
        SCMP_SYS(getegid)
    };

    // Add each explicitly permitted syscall.
    for (const int syscall_number : allowed_syscalls) {
        add_syscall_rule(context.get(), syscall_number);
    }

    // Activate the filter for the calling thread.
    const int result = seccomp_load(context.get());

    if (result < 0) {
        throw std::runtime_error(
            "SEC: failed to load seccomp filter: " +
            std::string(std::strerror(-result))
        );
    }
}


} // namespace forge
