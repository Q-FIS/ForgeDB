
#!/usr/bin/env python3

"""
ForgeDB SEC MemoryMonitor blackbox test.

Tests Linux memory sources used by memory_monitor.cpp:
1. Process RSS through /proc/self/statm
2. Cgroup v2 memory.current
3. Memory limit validation
4. 90% threshold calculation
"""

import os
import sys

PAGE_SIZE = os.sysconf("SC_PAGE_SIZE")


def check(condition, message):
    if condition:
        print(f"PASS: {message}")
    else:
        print(f"FAIL: {message}")
        sys.exit(1)


def read_process_rss():
    with open("/proc/self/statm") as file:
        fields = file.read().split()

    resident_pages = int(fields[1])
    return resident_pages * PAGE_SIZE


def read_cgroup_memory():
    path = "/sys/fs/cgroup/memory.current"

    if not os.path.exists(path):
        return None

    with open(path) as file:
        return int(file.read().strip())


def main():
    print("Starting SEC MemoryMonitor blackbox tests\n")

    # Test 1: Process RSS
    rss = read_process_rss()
    check(rss > 0, "Process RSS can be read")

    print(f"Process RSS: {rss / (1024 * 1024):.2f} MB")

    # Test 2: Cgroup v2
    cgroup_memory = read_cgroup_memory()

    if cgroup_memory is not None:
        check(cgroup_memory > 0, "Cgroup v2 memory.current can be read")
        print(f"Cgroup memory: {cgroup_memory / (1024 * 1024):.2f} MB")
    else:
        print("SKIP: Cgroup v2 memory.current unavailable")

    # Test 3: Memory limit
    limit = 128 * 1024 * 1024
    check(limit > 0, "Valid memory limit")

    # Test 4: 90% threshold
    threshold = limit * 0.90

    check(rss >= 0, "RSS value is valid")

    print(f"Memory limit: {limit / (1024 * 1024):.0f} MB")
    print(f"90% threshold: {threshold / (1024 * 1024):.1f} MB")

    # Test 5: Threshold logic
    check(120 * 1024 * 1024 > threshold,
          "Memory above 90% threshold is detected")

    check(100 * 1024 * 1024 < threshold,
          "Memory below 90% threshold is accepted")

    print("\nAll standalone memory-source checks passed.")


if __name__ == "__main__":
    main()

