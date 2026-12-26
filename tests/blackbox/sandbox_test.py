
"""
SEC-4 Linux process sandbox black-box tests.

Tests:
1. ForgeDB runs without root privileges.
2. PR_SET_NO_NEW_PRIVS is enabled.
3. Seccomp filter is active.
4. Core dumps are disabled.
5. RLIMIT_NOFILE soft limit equals hard limit.
6. ForgeDB remains operational with sandbox enabled.

Requires APP integration of:
    --user
    sandbox startup sequence
"""

import os
import sys

from harness import Check, forgedb


def read_status(pid):
    """Read Linux process status information."""

    with open(
        f"/proc/{pid}/status",
        encoding="utf-8"
    ) as file:
        return file.read()


def read_status_value(pid, field):
    """Extract a field from /proc/<pid>/status."""

    for line in read_status(pid).splitlines():
        if line.startswith(field + ":"):
            return line.split(":", 1)[1].strip()

    raise RuntimeError(
        f"Missing process status field: {field}"
    )


def read_effective_uid(pid):
    """Return the process effective UID."""

    values = read_status_value(pid, "Uid").split()
    return int(values[1])


def read_no_new_privs(pid):
    """Return the NoNewPrivs flag."""

    return int(
        read_status_value(pid, "NoNewPrivs")
    )


def read_seccomp_mode(pid):
    """Return the active seccomp mode."""

    return int(
        read_status_value(pid, "Seccomp")
    )


def read_process_limits(pid):
    """Read process resource limits."""

    with open(
        f"/proc/{pid}/limits",
        encoding="utf-8"
    ) as file:
        return file.read()


def find_limit(limits, prefix):
    """Find a resource limit entry."""

    for line in limits.splitlines():
        if line.startswith(prefix):
            return line.split()

    return None


def test_privilege_drop(check, pid):
    """Verify that ForgeDB is not running as root."""

    print("\n1. Testing privilege dropping")

    try:
        uid = read_effective_uid(pid)

        check(
            uid != 0,
            f"ForgeDB effective UID is non-root (UID={uid})"
        )

    except (OSError, RuntimeError, ValueError, IndexError) as error:
        check(False, f"Privilege inspection failed: {error}")


def test_no_new_privileges(check, pid):
    """Verify PR_SET_NO_NEW_PRIVS."""

    print("\n2. Testing no_new_privs")

    try:
        value = read_no_new_privs(pid)

        check(
            value == 1,
            f"NoNewPrivs is enabled (value={value})"
        )

    except (OSError, RuntimeError, ValueError) as error:
        check(False, f"NoNewPrivs inspection failed: {error}")


def test_seccomp(check, pid):
    """Verify that seccomp filtering is active."""

    print("\n3. Testing seccomp filter")

    try:
        mode = read_seccomp_mode(pid)

        check(
            mode == 2,
            f"Seccomp filter mode is active (mode={mode})"
        )

    except (OSError, RuntimeError, ValueError) as error:
        check(False, f"Seccomp inspection failed: {error}")


def test_core_dump_limit(check, limits):
    """Verify that core dumps are disabled."""

    print("\n4. Testing core dump limit")

    core_limit = find_limit(
        limits,
        "Max core file size"
    )

    check(
        core_limit is not None,
        "Core dump limit exists"
    )

    if core_limit is not None:
        check(
            core_limit[3] == "0"
            and core_limit[4] == "0",
            "Core dump soft and hard limits are zero"
        )


def test_nofile_limit(check, limits):
    """Verify RLIMIT_NOFILE configuration."""

    print("\n5. Testing open-file limit")

    nofile_limit = find_limit(
        limits,
        "Max open files"
    )

    check(
        nofile_limit is not None,
        "Open-file limit exists"
    )

    if nofile_limit is not None:
        soft_limit = int(nofile_limit[3])
        hard_limit = int(nofile_limit[4])

        check(
            soft_limit == hard_limit,
            "RLIMIT_NOFILE soft limit equals hard limit"
        )


def test_server_operational(check, db):
    """Verify that ForgeDB still handles requests."""

    print("\n6. Testing normal server operation")

    check(
        db.alive(),
        "ForgeDB remains alive with sandbox enabled"
    )


def main():
    check = Check()

    print("Starting ForgeDB SEC-4 sandbox tests")

    # This invocation assumes APP has integrated --user.
    # Run the black-box suite with sufficient permissions
    # to launch ForgeDB with the configured identity.
    username = os.environ.get("FORGE_TEST_USER", "nobody")

    with forgedb(
        sys.argv[1],
        4,
        "--user",
        username
    ) as db:

        pid = db.proc.pid

        try:
            limits = read_process_limits(pid)

            test_privilege_drop(check, pid)
            test_no_new_privileges(check, pid)
            test_seccomp(check, pid)
            test_core_dump_limit(check, limits)
            test_nofile_limit(check, limits)
            test_server_operational(check, db)

        except (OSError, RuntimeError) as error:
            check(
                False,
                f"Could not inspect sandboxed process: {error}"
            )

    check.finish()


if __name__ == "__main__":
    main()
