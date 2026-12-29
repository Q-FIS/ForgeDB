"""Security black-box tests: memory limit enforcement (507) and /metrics.   (owner: SEC)

Verifies that when ForgeDB is started with `--memory-limit`:
  1. `GET /metrics` exposes `forge_memory_used_bytes` and `forge_memory_limit_bytes`.
  2. Loading chunks eventually triggers HTTP 507 Insufficient Storage once usage exceeds 90%.
  3. After 507s start appearing, the server stays alive and `GET /health` + `POST /v1/search` keep working.
"""

import json
import re
import sys
import tempfile
import urllib.error
import urllib.request

import harness


DIM = 256
MEMORY_LIMIT = "32M"
EXPECTED_LIMIT_BYTES = 32 * 1024 * 1024


def request(port, path, method="GET", data=None):
    """Issue an HTTP request and return (status, headers, raw_body)."""
    url = f"http://127.0.0.1:{port}{path}"
    headers = {"Connection": "close"}
    if data is not None:
        headers["Content-Type"] = "application/json"

    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    try:
        resp = urllib.request.urlopen(req, timeout=10)
    except urllib.error.HTTPError as exc:
        resp = exc

    with resp:
        return resp.status, resp.headers, resp.read()


def check(condition, message):
    if not condition:
        raise AssertionError(message)


def parse_metric(text, name):
    m = re.search(rf"^{re.escape(name)}\s+(\d+)\s*$", text, re.MULTILINE)
    return int(m.group(1)) if m else None


def run_memory_limit_tests(server_binary):
    with tempfile.TemporaryDirectory(prefix="forgedb-memlimit-") as temp:
        with harness.forgedb(
            server_binary,
            DIM,
            "--memory-limit",
            MEMORY_LIMIT,
            data_dir=temp,
        ) as server:
            port = server.port

            # 1. /metrics reports memory used and configured limit.
            status, _, raw_metrics = request(port, "/metrics")
            check(status == 200, f"GET /metrics failed: {status}")
            metrics_text = raw_metrics.decode("utf-8", errors="replace")
            used = parse_metric(metrics_text, "forge_memory_used_bytes")
            limit = parse_metric(metrics_text, "forge_memory_limit_bytes")
            check(used is not None and used > 0, f"missing/zero forge_memory_used_bytes in:\n{metrics_text}")
            check(limit == EXPECTED_LIMIT_BYTES, f"expected limit {EXPECTED_LIMIT_BYTES}, got {limit}")

            # 2. Load large chunks until HTTP 507 Insufficient Storage is returned.
            vec = [0.01] * DIM
            vec[0] = 1.0
            payload_text = "x" * (64 * 1024)
            saw_201 = False
            saw_507 = False

            for i in range(4000):
                body = json.dumps(
                    {
                        "id": f"mem-{i}",
                        "doc_id": "memdoc",
                        "text": f"{payload_text}-{i}",
                        "vector": vec,
                    }
                ).encode("utf-8")
                status, _, raw = request(port, "/v1/chunks", method="POST", data=body)
                if status == 201:
                    saw_201 = True
                elif status == 507:
                    saw_507 = True
                    parsed = json.loads(raw.decode("utf-8"))
                    check("error" in parsed and parsed["error"], f"507 response missing error: {parsed}")
                    break
                else:
                    raise AssertionError(f"Unexpected status on chunk {i}: {status} {raw!r}")

            check(saw_201, "Expected at least one chunk write (201) before hitting memory limit")
            check(saw_507, "Never observed HTTP 507 after loading chunks under --memory-limit")

            # 3. Server stays alive and continues answering /health and searches.
            check(server.alive(), "Server died instead of returning 507")
            status, _, _ = request(port, "/health")
            check(status == 200, f"GET /health failed after 507: {status}")

            search_body = json.dumps({"mode": "vector", "vector": vec, "k": 5}).encode("utf-8")
            status, _, raw_search = request(port, "/v1/search", method="POST", data=search_body)
            check(status == 200, f"POST /v1/search failed after 507: {status}")
            hits = json.loads(raw_search.decode("utf-8")).get("hits", [])
            check(len(hits) > 0, "Expected search to return stored chunks after 507 refusal")


def run(server_binary):
    if server_binary == "fake":
        harness.skip("Memory limit tests require the real ForgeDB server")

    run_memory_limit_tests(server_binary)
    print("PASSED: black-box security tests")


if __name__ == "__main__":
    try:
        if len(sys.argv) < 2:
            harness.fail("Usage: security_test.py SERVER")
        run(sys.argv[1])
    except AssertionError as exc:
        harness.fail(str(exc))
    except Exception as exc:
        harness.fail(f"Unexpected security test error: {exc}")
