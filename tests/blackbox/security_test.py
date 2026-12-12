"""Security black-box tests: API keys, rate limiting, SIGHUP reload, and TLS."""

import json
import os
import shutil
import signal
import socket
import ssl
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

import harness


HEALTH_PATH = "/health"
SEARCH_PATH = "/v1/search"
SEARCH_BODY = json.dumps({"mode": "vector", "vector": [1.0, 0.0, 0.0, 0.0]}).encode("utf-8")
RATE_LIMIT = 50


def request(port, path, key=None, method="GET", data=None, ssl_context=None):
    """Make one HTTP/HTTPS request and return (status, headers, body)."""
    scheme = "https" if ssl_context is not None else "http"
    url = f"{scheme}://127.0.0.1:{port}{path}"
    headers = {"Connection": "close"}

    if data is not None:
        headers["Content-Type"] = "application/json"

    if key is not None:
        headers["Authorization"] = f"Bearer {key}"

    req = urllib.request.Request(url, data=data, headers=headers, method=method)

    try:
        response = urllib.request.urlopen(req, timeout=5, context=ssl_context)
    except urllib.error.HTTPError as exc:
        response = exc

    with response:
        body = response.read()
        return response.status, response.headers, body


def json_body(body):
    try:
        return json.loads(body.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError):
        return None


def check(condition, message):
    if not condition:
        raise AssertionError(message)


def run_api_key_tests(server_binary):
    with tempfile.TemporaryDirectory(prefix="forgedb-sec-") as temp:
        key_file = os.path.join(temp, "api-keys.txt")

        with open(key_file, "w", encoding="utf-8") as f:
            f.write("# initial key list\nkey-one\n")

        with harness.forgedb(
            server_binary,
            4,
            "--api-keys", key_file,
            "--rate-limit", str(RATE_LIMIT),
            data_dir=temp,
        ) as server:

            port = server.port

            # 1. Health must remain public.
            status, _, _ = request(port, HEALTH_PATH)
            check(status == 200, f"GET /health should be public; got {status}")

            # 2. Missing key must be rejected.
            status, headers, body = request(port, SEARCH_PATH, method="POST", data=SEARCH_BODY)
            check(status == 401, f"Missing API key should return 401; got {status}")
            check(
                headers.get("WWW-Authenticate") == "Bearer",
                "401 response must include WWW-Authenticate: Bearer",
            )
            check(
                json_body(body) == {"error": "missing or invalid API key"},
                f"Unexpected missing-key response body: {body!r}",
            )

            # 3. Invalid key must be rejected identically.
            status, headers, body = request(
                port, SEARCH_PATH, key="wrong-key", method="POST", data=SEARCH_BODY
            )
            check(status == 401, f"Invalid API key should return 401; got {status}")
            check(
                headers.get("WWW-Authenticate") == "Bearer",
                "Invalid-key response must include WWW-Authenticate: Bearer",
            )
            check(
                json_body(body) == {"error": "missing or invalid API key"},
                f"Unexpected invalid-key response body: {body!r}",
            )

            # 4. A valid key must pass authentication with 200.
            status, _, _ = request(
                port, SEARCH_PATH, key="key-one", method="POST", data=SEARCH_BODY
            )
            check(
                status == 200,
                f"Valid API key should return 200 on POST /v1/search; got {status}",
            )

            # 5. Send 300 rapid requests. With rate=50 and burst=100,
            # a sufficiently fast run must encounter rate limiting.
            rate_limited = 0

            for _ in range(300):
                status, headers, _ = request(
                    port, SEARCH_PATH, key="key-one", method="POST", data=SEARCH_BODY
                )

                if status == 429:
                    rate_limited += 1
                    retry_after = headers.get("Retry-After")
                    check(
                        retry_after is not None,
                        "429 response is missing Retry-After",
                    )
                    check(
                        retry_after.isdigit() and int(retry_after) >= 1,
                        f"Retry-After must be a positive whole number; got {retry_after!r}",
                    )

            check(
                rate_limited > 0,
                "300 rapid requests did not produce any 429 responses",
            )

            # 6. Allow the token bucket to refill, then retry.
            time.sleep(0.2)
            status, _, _ = request(
                port, SEARCH_PATH, key="key-one", method="POST", data=SEARCH_BODY
            )
            check(
                status == 200,
                f"Request did not recover to 200 after waiting; got {status}",
            )

            # 7. Replace the key file and signal the running server.
            with open(key_file, "w", encoding="utf-8") as f:
                f.write("key-two\n")

            server.proc.send_signal(signal.SIGHUP)

            # Wait briefly for the reload to take effect.
            new_key_status = None
            old_key_status = None
            deadline = time.monotonic() + 5

            while time.monotonic() < deadline:
                new_key_status, _, _ = request(
                    port, SEARCH_PATH, key="key-two", method="POST", data=SEARCH_BODY
                )
                old_key_status, _, _ = request(
                    port, SEARCH_PATH, key="key-one", method="POST", data=SEARCH_BODY
                )

                if new_key_status == 200 and old_key_status == 401:
                    break

                time.sleep(0.1)

            check(
                new_key_status == 200,
                f"New API key was not accepted after SIGHUP; got {new_key_status}",
            )
            check(
                old_key_status == 401,
                f"Old API key was not rejected after SIGHUP; got {old_key_status}",
            )


def generate_temp_ca_and_server_cert(cert_dir):
    script = os.path.join(harness.ROOT, "scripts", "make_test_cert.sh")
    subprocess.run(["bash", script], cwd=cert_dir, check=True, stdout=subprocess.DEVNULL)

    wrong_ca_key = os.path.join(cert_dir, "wrong-ca-key.pem")
    wrong_ca = os.path.join(cert_dir, "wrong-ca.pem")
    subprocess.run(
        [
            "openssl", "req", "-x509", "-newkey", "rsa:2048",
            "-keyout", wrong_ca_key, "-out", wrong_ca,
            "-days", "1", "-nodes", "-subj", "/CN=Wrong CA",
        ],
        check=True,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    return (
        os.path.join(cert_dir, "certs", "test-ca.pem"),
        os.path.join(cert_dir, "certs", "server-cert.pem"),
        os.path.join(cert_dir, "certs", "server-key.pem"),
        wrong_ca,
    )


def run_tls_tests(server_binary):
    if shutil.which("openssl") is None:
        return

    with tempfile.TemporaryDirectory(prefix="forgedb-tls-") as temp:
        ca_pem, server_cert, server_key, wrong_ca = generate_temp_ca_and_server_cert(temp)
        data_dir = os.path.join(temp, "data")

        with harness.forgedb(
            server_binary,
            4,
            "--tls-cert", server_cert,
            "--tls-key", server_key,
            data_dir=data_dir,
        ) as server:
            port = server.port

            # 1. Trusted CA succeeds over HTTPS.
            good_ctx = ssl.create_default_context(cafile=ca_pem)
            status, _, _ = request(port, HEALTH_PATH, ssl_context=good_ctx)
            check(status == 200, f"HTTPS GET /health with trusted CA failed; got {status}")

            # 2. Plain HTTP client to TLS port fails cleanly; server stays alive.
            with socket.create_connection(("127.0.0.1", port), timeout=5) as s:
                s.sendall(b"GET /health HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")
                raw = s.recv(1024)
                check(not raw.startswith(b"HTTP/1.1 200"), "TLS port must not serve plain HTTP")

            check(server.alive(), "Server crashed after plain-HTTP client connected to TLS port")

            # 3. Wrong CA refuses to verify the server certificate.
            wrong_ctx = ssl.create_default_context(cafile=wrong_ca)
            rejected = False
            try:
                request(port, HEALTH_PATH, ssl_context=wrong_ctx)
            except (urllib.error.URLError, ssl.SSLError):
                rejected = True
            check(rejected, "Client with wrong CA must refuse to connect")


def run(server_binary):
    if server_binary == "fake":
        harness.skip("Security tests require the real ForgeDB server")

    run_api_key_tests(server_binary)
    run_tls_tests(server_binary)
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
