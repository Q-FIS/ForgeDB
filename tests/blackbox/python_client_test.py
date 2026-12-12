"""Black-box tests for the Python client (clients/python/forgedb.py).   (owner: CLI)

    python3 tests/blackbox/python_client_test.py fake
    python3 tests/blackbox/python_client_test.py build/debug/forgedb
"""

# Used to verify HTTPException subclasses raised when reconnect fails twice.
import http.client

# Used to serialize/deserialize mock server JSON responses.
import json

# Used to build the path to clients/python for importing forgedb.py.
import os

# Used for raw TCP test servers that inspect connection reuse and dropped sockets.
import socket

# Used to read CLI arguments and extend sys.path.
import sys

# Used to run lightweight mock servers concurrently with client test calls.
import threading

# Used to build a deterministic HTTP 500 mock server.
from http.server import BaseHTTPRequestHandler, HTTPServer

# Shared ForgeDB black-box test helpers (harness.py).
from harness import Check, ROOT, forgedb, free_port

# Add clients/python to Python's import search path so `import forgedb` loads our client.
sys.path.insert(0, os.path.join(ROOT, "clients", "python"))

# Import the client and exception classes under test.
from forgedb import AlreadyExists, ForgeDB, ForgeError  # noqa: E402


class ArrayLikeVector:
    """Minimal iterable mimicking a NumPy vector without importing NumPy."""

    def __init__(self, values) -> None:
        """Stores a copy of the input values for iteration."""
        # Convert input sequence into an internal list.
        self._values = list(values)

    def __iter__(self):
        """Yields vector components sequentially, just like a NumPy 1D array."""
        # Return an iterator over the stored elements.
        return iter(self._values)


def _read_http_request(conn: socket.socket) -> tuple[str, bytes] | None:
    """Reads one HTTP/1.x request from a connected socket, or None on clean EOF."""
    # Accumulate incoming TCP bytes until the HTTP header terminator (\r\n\r\n) arrives.
    buf = b""
    while b"\r\n\r\n" not in buf:
        # Read up to 4 KiB from the client socket.
        chunk = conn.recv(4096)
        # Empty read before headers means the client closed the connection cleanly.
        if not chunk:
            return None
        # Append received bytes to the buffer.
        buf += chunk

    # Split raw HTTP message into header block and any already-received body prefix.
    head, _, rest = buf.partition(b"\r\n\r\n")
    # Split HTTP headers into individual CRLF-delimited lines.
    lines = head.decode("latin-1").split("\r\n")
    # First line is the HTTP request line (e.g., "GET /health HTTP/1.1").
    request_line = lines[0]

    # Parse Content-Length so we know how many body bytes belong to this request.
    content_length = 0
    for line in lines[1:]:
        # Separate header name and value around the first colon.
        name, _, value = line.partition(":")
        if name.strip().lower() == "content-length":
            content_length = int(value.strip())

    # Continue reading until the full Content-Length body has arrived.
    body = rest
    while len(body) < content_length:
        chunk = conn.recv(4096)
        # EOF mid-body indicates a truncated request.
        if not chunk:
            raise ConnectionError("unexpected EOF in request body")
        body += chunk

    # Return the request line and exact body slice for this HTTP request.
    return request_line, body[:content_length]


def _send_json_response(conn: socket.socket, status: int, obj: dict) -> None:
    """Sends a minimal HTTP/1.1 JSON response without a Connection: close header."""
    # Encode the response dictionary as UTF-8 JSON bytes.
    payload = json.dumps(obj).encode("utf-8")
    # Pick a standard reason phrase for the status line.
    reason = "OK" if status == 200 else "Error"
    # Build HTTP/1.1 headers with Content-Length so keep-alive stays enabled.
    headers = (
        f"HTTP/1.1 {status} {reason}\r\n"
        f"Content-Type: application/json\r\n"
        f"Content-Length: {len(payload)}\r\n"
        f"\r\n"
    ).encode("latin-1")
    # Write headers and JSON payload together to the socket.
    conn.sendall(headers + payload)


def test_against_fake_server(check: Check, server_arg: str, extra_args: list[str]) -> None:
    """Exercises all ForgeDB methods, errors, special IDs, and 500 kept-alive puts."""
    print("fake/real server operations")
    # Start the target server (fake_server.py or real forgedb binary) with vector dim=4.
    with forgedb(server_arg, 4, *extra_args) as db:
        # Open a ForgeDB client using context-manager syntax.
        with ForgeDB("127.0.0.1", db.port, timeout=10.0) as client:
            # Verify health() on an empty database.
            health = client.health()
            check(
                health == {"status": "ok", "chunks": 0, "dim": 4},
                f"health() on empty DB (got {health!r})",
            )

            # Put first chunk with explicit metadata dict and list vector.
            row0 = client.put(
                id="infosys:p1",
                doc_id="infosys_fy25",
                text="Revenue rose to ₹1,45,000 crore in FY2025.",
                vector=[1, 0, 0, 0],
                meta={"company": "infosys", "fy": "FY2025"},
            )
            check(row0 == 0, f"put() first chunk returns row 0 (got {row0})")

            # Put second chunk without meta and with a custom iterable vector (like a NumPy array).
            row1 = client.put(
                id="tcs:p1",
                doc_id="tcs_fy25",
                text="TCS revenue grew; profit fell.",
                vector=ArrayLikeVector([0, 1, 0, 0]),
            )
            check(row1 == 1, f"put() without meta returns row 1 (got {row1})")

            # Put third chunk using a tuple vector and metadata.
            row2 = client.put(
                id="infosys:p2",
                doc_id="infosys_fy25",
                text="Profit and profit margin improved.",
                vector=(0.9, 0.1, 0, 0),
                meta={"company": "infosys", "fy": "FY2025"},
            )
            check(row2 == 2, f"put() third chunk returns row 2 (got {row2})")

            # Test special IDs containing '/', ':', '?', '#', '%', and non-ASCII characters.
            special_ids = [
                "folder/sub:item/1",
                "org:dept/file?v=1#sec%20₹",
            ]
            for idx, special_id in enumerate(special_ids):
                # Store chunk with special ID.
                r = client.put(
                    id=special_id,
                    doc_id="special_doc",
                    text=f"special chunk {idx}",
                    vector=[0, 0, 1, idx + 1],
                    meta={"kind": "special"},
                )
                check(r == 3 + idx, f"put() special id {special_id!r} -> row {3 + idx} (got {r})")
                # Retrieve the chunk back to confirm URL percent-encoding/decoding worked.
                got = client.get(special_id)
                check(
                    isinstance(got, dict)
                    and got.get("id") == special_id
                    and got.get("doc_id") == "special_doc"
                    and got.get("meta") == {"kind": "special"},
                    f"get() special id {special_id!r} round-trips (got {got!r})",
                )

            # Retrieve stored chunk with metadata and verify fields.
            got0 = client.get("infosys:p1")
            check(
                isinstance(got0, dict)
                and got0.get("id") == "infosys:p1"
                and got0.get("meta") == {"company": "infosys", "fy": "FY2025"},
                f"get('infosys:p1') returns stored chunk (got {got0!r})",
            )

            # Retrieve stored chunk added without meta and verify float vector conversion and meta={}.
            got1 = client.get("tcs:p1")
            check(
                isinstance(got1, dict)
                and got1.get("meta") == {}
                and got1.get("vector") == [0.0, 1.0, 0.0, 0.0],
                f"get('tcs:p1') converts vector to floats and defaults meta={{}} (got {got1!r})",
            )

            # Verify get() returns None (does not raise) when server responds with 404.
            check(client.get("does/not:exist") is None, "get() unknown id returns None on 404")

            # Verify putting a duplicate ID raises AlreadyExists (HTTP 409).
            try:
                client.put("infosys:p1", "infosys_fy25", "dup", [1, 0, 0, 0])
                check(False, "duplicate id raises AlreadyExists")
            except AlreadyExists as err:
                check(
                    isinstance(err, ForgeError) and err.status == 409 and bool(err.message),
                    f"duplicate id raises AlreadyExists(409) (got status={err.status}, msg={err.message!r})",
                )

            # Verify invalid requests trigger ForgeError with HTTP 400.
            bad_calls = [
                ("wrong vector dimension", lambda: client.put("bad1", "d", "t", [1, 0])),
                ("all-zero vector", lambda: client.put("bad2", "d", "t", [0, 0, 0, 0])),
                ("empty id", lambda: client.put("", "d", "t", [1, 0, 0, 0])),
                ("search k=0", lambda: client.search(vector=[1, 0, 0, 0], k=0)),
                ("search invalid mode", lambda: client.search(vector=[1, 0, 0, 0], mode="magic")),
                ("search missing vector and text", lambda: client.search()),
            ]
            for label, fn in bad_calls:
                try:
                    fn()
                    check(False, f"{label} raises ForgeError(400)")
                except ForgeError as err:
                    check(
                        err.status == 400 and not isinstance(err, AlreadyExists) and bool(err.message),
                        f"{label} raises ForgeError(400) (got {err.status}: {err.message!r})",
                    )

            # Test search(vector=...) with mode=None auto-selecting vector mode.
            hits = client.search(vector=[1, 0, 0, 0], k=2)
            check(
                [h["id"] for h in hits] == ["infosys:p1", "infosys:p2"],
                f"search(vector=...) auto-selects vector mode (got {[h['id'] for h in hits]})",
            )

            # Test search(text=...) with mode=None auto-selecting keyword mode.
            hits = client.search(text="profit", k=5)
            check(
                [h["id"] for h in hits] == ["infosys:p2", "tcs:p1"],
                f"search(text=...) auto-selects keyword mode (got {[h['id'] for h in hits]})",
            )

            # Test search(vector=..., text=...) with mode=None matches explicit mode="hybrid".
            hits = client.search(vector=[0, 1, 0, 0], text="profit", k=3)
            explicit_hybrid = client.search(vector=[0, 1, 0, 0], text="profit", k=3, mode="hybrid")
            check(
                len(hits) == 3
                and [h["id"] for h in hits] == [h["id"] for h in explicit_hybrid]
                and hits[0]["id"] in ("tcs:p1", "infosys:p2"),
                f"search(vector=..., text=...) auto-selects hybrid mode (got {[h['id'] for h in hits]})",
            )

            # Test search filtering by both doc_id and metadata key-value pairs.
            hits = client.search(
                vector=[0, 1, 0, 0],
                k=5,
                mode="vector",
                doc_id="infosys_fy25",
                meta={"company": "infosys"},
            )
            check(
                [h["id"] for h in hits] == ["infosys:p2", "infosys:p1"],
                f"search() filters by doc_id and meta (got {[h['id'] for h in hits]})",
            )

            # Test keyword search with no matching terms returns an empty list.
            hits = client.search(text="nonexistenttermxyz", mode="keyword")
            check(hits == [], f"search() with no matches returns [] (got {hits!r})")

            # Record current chunk count and underlying TCP socket before bulk puts.
            start_row = client.health()["chunks"]
            sock_before = client._conn.sock
            sock_fd = sock_before.fileno() if sock_before is not None else -1

            # Execute 500 puts sequentially through the single reusable HTTPConnection.
            all_rows_ok = True
            for i in range(500):
                r = client.put(
                    id=f"bulk/item:{i}",
                    doc_id="bulk_doc",
                    text=f"bulk chunk number {i}",
                    vector=[1.0, float(i + 1), 0.0, 0.0],
                    meta={"batch": "500"},
                )
                # Confirm each put gets the next consecutive row index.
                if r != start_row + i:
                    all_rows_ok = False
                    break

            # Capture the socket after 500 puts to confirm no reconnect occurred.
            sock_after = client._conn.sock
            check(all_rows_ok, "500 sequential puts return sequential row numbers")
            check(
                sock_before is not None and sock_after is sock_before and sock_after.fileno() == sock_fd,
                "500 puts reused the exact same underlying socket",
            )
            check(
                client.health()["chunks"] == start_row + 500,
                f"health() reports {start_row + 500} chunks after 500 puts",
            )

        # Verify exiting the `with ForgeDB(...)` block closed the underlying TCP socket.
        check(client._conn.sock is None, "context manager exit closes the underlying socket")


def test_connection_reuse_count(check: Check) -> None:
    """Verifies multiple API calls result in only a single TCP accept()."""
    print("connection reuse count")
    # Reserve an ephemeral localhost port for our counting TCP server.
    port = free_port()
    # Track how many TCP connections the server accepts.
    accepted = 0
    # Signal used to stop the background server thread cleanly.
    stop_event = threading.Event()
    # Create a listening TCP socket.
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", port))
    srv.listen(4)
    # Short accept timeout so the server loop checks stop_event regularly.
    srv.settimeout(0.2)

    def serve() -> None:
        """Accepts connections and serves keep-alive HTTP/1.1 requests until stopped."""
        nonlocal accepted
        while not stop_event.is_set():
            try:
                conn, _ = srv.accept()
            except TimeoutError:
                continue
            except OSError:
                break
            # Increment connection count for each accepted TCP socket.
            accepted += 1
            with conn:
                conn.settimeout(2.0)
                # Keep reading requests on the same socket for HTTP/1.1 keep-alive.
                while not stop_event.is_set():
                    req = _read_http_request(conn)
                    if req is None:
                        break
                    line, _ = req
                    # Dispatch minimal canned responses matching the ForgeDB API endpoints.
                    if line.startswith("GET /health "):
                        _send_json_response(conn, 200, {"status": "ok", "chunks": 0, "dim": 4})
                    elif line.startswith("POST /v1/chunks "):
                        _send_json_response(conn, 201, {"id": "c1", "row": 0})
                    elif line.startswith("GET /v1/chunks/"):
                        _send_json_response(
                            conn,
                            200,
                            {"id": "c1", "doc_id": "d", "text": "t", "vector": [1.0, 0.0, 0.0, 0.0], "meta": {}},
                        )
                    else:
                        _send_json_response(conn, 200, {"hits": [], "took_ms": 0.1})

    # Start the counting server on a background daemon thread.
    thread = threading.Thread(target=serve, daemon=True)
    thread.start()
    try:
        # Exercise every method without a context manager, then call close() explicitly.
        db = ForgeDB("127.0.0.1", port, timeout=5.0)
        db.health()
        db.put("c1", "d", "t", [1, 0, 0, 0])
        db.get("c1")
        db.search(vector=[1, 0, 0, 0])
        db.health()
        db.close()
        # Verify close() released the socket and all 5 requests used 1 TCP connection.
        check(db._conn.sock is None, "explicit close() closes the underlying socket")
        check(accepted == 1, f"five requests opened only 1 TCP connection (accepted={accepted})")
    finally:
        # Stop the server thread and close the listening socket.
        stop_event.set()
        srv.close()
        thread.join(timeout=2.0)


def test_http_500(check: Check) -> None:
    """Verifies HTTP 500 JSON and plain-text errors raise ForgeError(500, ...)."""
    print("HTTP 500 handling")

    class ErrorHandler(BaseHTTPRequestHandler):
        """Mock HTTP handler returning 500 errors in JSON (GET) and text (POST)."""

        # Use HTTP/1.1 keep-alive to match ForgeDB's protocol.
        protocol_version = "HTTP/1.1"

        def log_message(self, *args) -> None:
            """Suppresses standard stderr request logging during tests."""
            pass

        def do_GET(self) -> None:
            """Responds with HTTP 500 and a ForgeDB-style JSON error object."""
            body = json.dumps({"error": "internal failure"}).encode("utf-8")
            self.send_response(500)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_POST(self) -> None:
            """Drains request body and responds with HTTP 500 and plain text."""
            n = int(self.headers.get("Content-Length") or 0)
            if n:
                self.rfile.read(n)
            body = b"unexpected plain text failure"
            self.send_response(500)
            self.send_header("Content-Type", "text/plain")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    # Start the HTTP 500 mock server on a free port.
    port = free_port()
    server = HTTPServer(("127.0.0.1", port), ErrorHandler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        with ForgeDB("127.0.0.1", port, timeout=5.0) as client:
            # Verify JSON 500 response raises ForgeError with status=500 and extracted error message.
            try:
                client.health()
                check(False, "HTTP 500 JSON response raises ForgeError")
            except ForgeError as err:
                check(
                    err.status == 500 and err.message == "internal failure",
                    f"HTTP 500 JSON -> ForgeError(500, 'internal failure') (got {err.status}, {err.message!r})",
                )

            # Verify plain-text 500 response raises ForgeError with status=500 and fallback text.
            try:
                client.search(vector=[1, 0, 0, 0])
                check(False, "HTTP 500 plain-text response raises ForgeError")
            except ForgeError as err:
                check(
                    err.status == 500 and "unexpected plain text failure" in err.message,
                    f"HTTP 500 text -> ForgeError(500) (got {err.status}, {err.message!r})",
                )
    finally:
        # Shut down the mock HTTP server cleanly.
        server.shutdown()
        server.server_close()
        thread.join(timeout=2.0)


def test_reconnect_on_server_close(check: Check) -> None:
    """Verifies ForgeDB reconnects once if the server closes the connection between calls."""
    print("reconnect after server closes connection")

    # Case 1: server closes connection after first response; second call succeeds on reconnect.
    port = free_port()
    # Event signaled once the server has actually closed the first client socket.
    closed_first = threading.Event()
    accepts = 0
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", port))
    srv.listen(4)
    srv.settimeout(2.0)

    def serve_close_once() -> None:
        """Serves one request, closes the socket abruptly, then serves the reconnected call."""
        nonlocal accepts
        # First connection: answer one request, then close without sending Connection: close.
        conn1, _ = srv.accept()
        accepts += 1
        with conn1:
            _read_http_request(conn1)
            _send_json_response(conn1, 200, {"status": "ok", "chunks": 1, "dim": 4})
        # Notify the test thread that conn1 is now closed on the server side.
        closed_first.set()

        # Second connection: answer the client's transparent retry.
        conn2, _ = srv.accept()
        accepts += 1
        with conn2:
            _read_http_request(conn2)
            _send_json_response(conn2, 200, {"status": "ok", "chunks": 2, "dim": 4})

    thread = threading.Thread(target=serve_close_once, daemon=True)
    thread.start()
    try:
        with ForgeDB("127.0.0.1", port, timeout=5.0) as client:
            # First request succeeds and leaves the client holding the keep-alive socket.
            first = client.health()
            check(first.get("chunks") == 1, f"first health() succeeds (got {first!r})")
            # Wait until the server has definitely closed that socket.
            closed_first.wait(timeout=2.0)
            # Second request detects the closed socket, reconnects once, and succeeds.
            second = client.health()
            check(
                second.get("chunks") == 2 and accepts == 2,
                f"second health() reconnects after server closed socket (got {second!r}, accepts={accepts})",
            )
    finally:
        srv.close()
        thread.join(timeout=2.0)

    # Case 2: server closes both the stale attempt and the single retry -> raises after 1 retry.
    port2 = free_port()
    closed_first2 = threading.Event()
    accepts2 = 0
    srv2 = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv2.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv2.bind(("127.0.0.1", port2))
    srv2.listen(4)
    srv2.settimeout(2.0)

    def serve_close_repeatedly() -> None:
        """Serves request 1, closes, then closes the retry connection without responding."""
        nonlocal accepts2
        # First connection: succeed once, then close the socket.
        conn1, _ = srv2.accept()
        accepts2 += 1
        with conn1:
            _read_http_request(conn1)
            _send_json_response(conn1, 200, {"status": "ok", "chunks": 0, "dim": 4})
        closed_first2.set()

        # Accept the single reconnect and close it immediately without sending any response.
        try:
            conn2, _ = srv2.accept()
            accepts2 += 1
            conn2.close()
            # Briefly wait to ensure the client does not attempt a second retry.
            srv2.settimeout(0.2)
            extra, _ = srv2.accept()
            accepts2 += 1
            extra.close()
        except (TimeoutError, OSError):
            pass

    thread2 = threading.Thread(target=serve_close_repeatedly, daemon=True)
    thread2.start()
    try:
        with ForgeDB("127.0.0.1", port2, timeout=5.0) as client:
            # Establish the initial keep-alive connection.
            client.health()
            # Wait for the server to close connection 1.
            closed_first2.wait(timeout=2.0)
            # Next call should fail after exactly 1 reconnect attempt (total accepts == 2).
            raised = False
            try:
                client.health()
            except (http.client.HTTPException, ConnectionError):
                raised = True
            check(
                raised and accepts2 == 2,
                f"client retries at most once when reconnect also closes (raised={raised}, accepts={accepts2})",
            )
    finally:
        srv2.close()
        thread2.join(timeout=2.0)


def main() -> None:
    """Runs the Python client black-box test suite."""
    # Default to "fake" if invoked directly without a server argument.
    server_arg = sys.argv[1] if len(sys.argv) > 1 else "fake"
    # Forward any extra server flags (e.g., --io epoll) when testing the real binary.
    extra_args = sys.argv[2:]
    # Initialize the shared pass/fail check collector from harness.py.
    check = Check()
    # Run all test groups against fake/real ForgeDB and specialized mock servers.
    test_against_fake_server(check, server_arg, extra_args)
    test_connection_reuse_count(check)
    test_http_500(check)
    test_reconnect_on_server_close(check)
    # Print final PASSED summary or exit non-zero if any check failed.
    check.finish()


# Run the test suite only when executed as a script.
if __name__ == "__main__":
    main()
