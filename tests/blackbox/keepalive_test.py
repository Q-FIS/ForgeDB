"""Keep-alive, idle timeouts, pipelining, and close semantics.   (owner: CONN)

    python3 tests/blackbox/keepalive_test.py fake
    python3 tests/blackbox/keepalive_test.py build/debug/forgedb
"""

import socket
import sys
import time

from harness import Check, build_request, forgedb, http_request, parse_body


def read_pipelined_responses(sock: socket.socket, count: int) -> list[tuple[int, dict[str, str], bytes]]:
    """Read `count` back-to-back HTTP responses from one socket without losing buffered bytes."""
    buf = b""
    responses: list[tuple[int, dict[str, str], bytes]] = []

    for _ in range(count):
        while b"\r\n\r\n" not in buf:
            part = sock.recv(65536)
            if not part:
                raise ConnectionError(f"connection closed after {len(responses)}/{count} pipelined responses")
            buf += part

        head, _, rest = buf.partition(b"\r\n\r\n")
        lines = head.decode("latin-1").split("\r\n")
        status = int(lines[0].split(" ", 2)[1])
        headers: dict[str, str] = {}
        for line in lines[1:]:
            name, _, value = line.partition(":")
            headers[name.strip().lower()] = value.strip()

        length = int(headers.get("content-length", "0"))
        while len(rest) < length:
            part = sock.recv(65536)
            if not part:
                raise ConnectionError("connection closed mid-body in pipelined response")
            rest += part

        responses.append((status, headers, rest[:length]))
        buf = rest[length:]

    return responses


def main() -> None:
    check = Check()
    with forgedb(sys.argv[1], 4, "--idle-timeout-ms", "500", *sys.argv[2:]) as db:
        # 1. 100 sequential requests on one persistent connection all succeed.
        with socket.create_connection(("127.0.0.1", db.port), timeout=10) as s:
            ok_count = 0
            for _ in range(100):
                status, _, body = http_request(s, build_request("GET", "/health"))
                if status == 200 and parse_body(body).get("status") == "ok":
                    ok_count += 1
            check(ok_count == 100, f"100 sequential keep-alive requests on one socket ({ok_count}/100 ok)")

        # 2. 3 pipelined requests in one send get 3 responses, in order.
        chunk = {
            "id": "pipe:1",
            "doc_id": "doc1",
            "text": "pipelining test",
            "vector": [1, 0, 0, 0],
            "meta": {},
        }
        status, _ = db.call("POST", "/v1/chunks", chunk)
        check(status == 201, f"setup chunk for pipelining -> 201 (got {status})")

        with socket.create_connection(("127.0.0.1", db.port), timeout=10) as s:
            r1 = build_request("GET", "/v1/chunks/pipe:1")
            r2 = build_request("GET", "/v1/chunks/missing")
            r3 = build_request("GET", "/health")
            s.sendall(r1 + r2 + r3)

            resps = read_pipelined_responses(s, 3)
            in_order = (
                resps[0][0] == 200
                and parse_body(resps[0][2]).get("id") == "pipe:1"
                and resps[1][0] == 404
                and resps[2][0] == 200
                and parse_body(resps[2][2]).get("status") == "ok"
            )
            check(
                in_order,
                f"3 pipelined requests in one send -> [200, 404, 200] in order (got {[r[0] for r in resps]})",
            )

        # 3. A silent connection is closed by the server after ~0.5 s (and not before 0.4 s).
        with socket.create_connection(("127.0.0.1", db.port), timeout=5) as s:
            s.settimeout(3.0)
            t0 = time.monotonic()
            eof = s.recv(1)
            elapsed = time.monotonic() - t0
            check(
                eof == b"" and 0.4 <= elapsed <= 2.0,
                f"idle connection closed after ~0.5 s, not before 0.4 s (eof={eof!r}, elapsed={elapsed:.3f}s)",
            )

        # 4a. Connection: close -> closed immediately after the response.
        with socket.create_connection(("127.0.0.1", db.port), timeout=5) as s:
            status, headers, _ = http_request(s, build_request("GET", "/health", keep_alive=False))
            s.settimeout(1.0)
            eof = s.recv(1)
            check(
                status == 200 and headers.get("connection", "").lower() == "close" and eof == b"",
                f"HTTP/1.1 Connection: close -> closed after response (status={status}, eof={eof!r})",
            )

        # 4b. HTTP/1.0 without Connection: keep-alive -> closed immediately after the response.
        with socket.create_connection(("127.0.0.1", db.port), timeout=5) as s:
            raw_10 = b"GET /health HTTP/1.0\r\nHost: localhost\r\n\r\n"
            status, headers, _ = http_request(s, raw_10)
            s.settimeout(1.0)
            eof = s.recv(1)
            check(
                status == 200 and headers.get("connection", "").lower() == "close" and eof == b"",
                f"HTTP/1.0 without keep-alive -> closed after response (status={status}, eof={eof!r})",
            )

    check.finish()


if __name__ == "__main__":
    main()