
"""
ForgeDB security blackbox tests.
Component: SEC

The shared harness handles unimplemented server exit code 77.
"""

import sys

from harness import forgedb, Check, raise_fd_limit


def main():
    if len(sys.argv) < 2:
        print("Usage: security_test.py FORGEDB_EXECUTABLE")
        sys.exit(2)

    executable = sys.argv[1]

    try:
        raise_fd_limit(8192)
    except (OSError, ValueError) as error:
        print(f"WARNING: Could not raise file descriptor limit: {error}")

    checks = Check()

    with forgedb(executable, dim=4096) as server:
        print(f"Security review server started on port {server.port}")

        checks(server.alive(), "Server remains alive after startup")

        checks.finish()


if __name__ == "__main__":
    main()
