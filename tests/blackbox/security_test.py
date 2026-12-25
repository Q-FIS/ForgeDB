
"""
Security black-box tests: API keys, rate limiting and key reload.

Tests:
1. Missing API key returns HTTP 401.
2. Invalid API key returns HTTP 401.
3. Valid API key allows requests.
4. GET /health remains publicly accessible.
5. Per-key rate limiting returns HTTP 429.
6. Retry-After is present on rate-limited responses.
7. Requests succeed again after token refill.
8. SIGHUP reloads API keys without restarting the server.
"""

import json
import os
import signal
import socket
import sys
import tempfile
import time

from harness import Check, forgedb, http_request, parse_body


# Test credentials. These are deliberately test-only values.
OLD_KEY = "forge-test-old-key-123456"
WRONG_KEY = "forge-test-invalid-key-999999"
NEW_KEY = "forge-test-new-key-654321"

RATE_LIMIT = 50

SEARCH_BODY = {
    "mode": "keyword",
    "text": "security-test",
    "k": 1
}


def api_request(db, method, path, key=None, body=None):
    """
    Send an HTTP request with an optional Bearer API key.

    Returns:
        (status, headers, parsed_body)
    """

    payload = b"" if body is None else json.dumps(body).encode("utf-8")

    request = (
        f"{method} {path} HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Connection: close\r\n"
    )

    if key is not None:
        request += f"Authorization: Bearer {key}\r\n"

    if body is not None:
        request += "Content-Type: application/json\r\n"

    request += f"Content-Length: {len(payload)}\r\n"
    request += "\r\n"

    raw_request = request.encode("utf-8") + payload

    with socket.create_connection(
        ("127.0.0.1", db.port),
        timeout=10
    ) as sock:
        status, headers, response_data = http_request(
            sock,
            raw_request
        )

    return status, headers, parse_body(response_data)


def valid_request(db, key):
    """
    Send an authenticated request to an endpoint
    that should return HTTP 200.
    """

    return api_request(
        db,
        "POST",
        "/v1/search",
        key,
        SEARCH_BODY
    )


def check_unauthorized(check, status, headers, body, description):
    """
    Verify the expected HTTP 401 authentication response.
    """

    check(
        status == 401,
        f"{description}: HTTP 401 (got {status})"
    )

    check(
        isinstance(body, dict)
        and body.get("error") == "missing or invalid API key",
        f"{description}: correct JSON error body (got {body!r})"
    )

    check(
        headers.get("www-authenticate", "").lower() == "bearer",
        f"{description}: WWW-Authenticate: Bearer"
    )


def write_keys(path, keys):
    """
    Rewrite the API key file.

    Each key occupies one line.
    """

    with open(path, "w", encoding="utf-8") as file:
        for key in keys:
            file.write(key + "\n")


def main():
    check = Check()

    with tempfile.TemporaryDirectory(
        prefix="forge-security-"
    ) as temp_dir:

        key_file = os.path.join(temp_dir, "api-keys.txt")

        # Initially, only OLD_KEY is valid.
        write_keys(key_file, [OLD_KEY])

        print("Starting ForgeDB with API-key authentication")

        with forgedb(
            sys.argv[1],
            4,
            "--api-keys",
            key_file,
            "--rate-limit",
            str(RATE_LIMIT)
        ) as db:

            # --------------------------------------------------
            # 1. Public health endpoint
            # --------------------------------------------------

            print("\n1. Testing public health endpoint")

            status, headers, body = api_request(
                db,
                "GET",
                "/health"
            )

            check(
                status == 200,
                f"GET /health without API key -> 200 (got {status})"
            )

            # --------------------------------------------------
            # 2. Missing API key
            # --------------------------------------------------

            print("\n2. Testing missing API key")

            status, headers, body = api_request(
                db,
                "POST",
                "/v1/search",
                body=SEARCH_BODY
            )

            check_unauthorized(
                check,
                status,
                headers,
                body,
                "Missing API key"
            )

            # --------------------------------------------------
            # 3. Invalid API key
            # --------------------------------------------------

            print("\n3. Testing invalid API key")

            status, headers, body = valid_request(
                db,
                WRONG_KEY
            )

            check_unauthorized(
                check,
                status,
                headers,
                body,
                "Invalid API key"
            )

            # --------------------------------------------------
            # 4. Valid API key
            # --------------------------------------------------

            print("\n4. Testing valid API key")

            status, headers, body = valid_request(
                db,
                OLD_KEY
            )

            check(
                status == 200,
                f"Valid API key -> HTTP 200 (got {status})"
            )

            # --------------------------------------------------
            # 5. Rate limiting
            # --------------------------------------------------

            print("\n5. Testing per-key rate limiting")

            total_requests = 300
            accepted = 0
            rate_limited = 0
            retry_after_valid = True

            for _ in range(total_requests):

                status, headers, body = valid_request(
                    db,
                    OLD_KEY
                )

                if status == 200:
                    accepted += 1

                elif status == 429:
                    rate_limited += 1

                    retry_after = headers.get("retry-after")

                    if retry_after is None:
                        retry_after_valid = False
                    else:
                        try:
                            retry_seconds = int(retry_after)

                            if retry_seconds < 1:
                                retry_after_valid = False

                        except ValueError:
                            retry_after_valid = False

                else:
                    check(
                        False,
                        f"Unexpected status during rate test: {status}"
                    )

            check(
                rate_limited > 0,
                f"300 fast requests produce HTTP 429 "
                f"(accepted={accepted}, rejected={rate_limited})"
            )

            check(
                retry_after_valid,
                "Every HTTP 429 response has a valid Retry-After header"
            )

            # --------------------------------------------------
            # 6. Token refill
            # --------------------------------------------------

            print("\n6. Testing recovery after token refill")

            # At 50 tokens per second, 2.1 seconds is enough
            # to refill a bucket with burst capacity 100.
            time.sleep(2.1)

            status, headers, body = valid_request(
                db,
                OLD_KEY
            )

            check(
                status == 200,
                f"Request succeeds after refill -> HTTP 200 (got {status})"
            )

            # --------------------------------------------------
            # 7. SIGHUP key reload
            # --------------------------------------------------

            print("\n7. Testing SIGHUP API-key reload")

            # Replace OLD_KEY with NEW_KEY.
            write_keys(key_file, [NEW_KEY])

            # Request the running server to reload its key file.
            db.proc.send_signal(signal.SIGHUP)

            # Wait for the new key to become active.
            new_key_accepted = False
            deadline = time.monotonic() + 5

            while time.monotonic() < deadline:

                if not db.alive():
                    break

                status, headers, body = valid_request(
                    db,
                    NEW_KEY
                )

                if status == 200:
                    new_key_accepted = True
                    break

                if status not in (401,):
                    break

                time.sleep(0.1)

            check(
                new_key_accepted,
                "New API key is accepted after SIGHUP"
            )

            # Verify that the old key is no longer accepted.
            old_key_rejected = False
            deadline = time.monotonic() + 5

            while time.monotonic() < deadline:

                if not db.alive():
                    break

                status, headers, body = valid_request(
                    db,
                    OLD_KEY
                )

                if status == 401:
                    old_key_rejected = True
                    break

                if status not in (200, 429):
                    break

                time.sleep(0.1)

            check(
                old_key_rejected,
                "Old API key is rejected after SIGHUP"
            )

            # --------------------------------------------------
            # 8. Key removal and addition
            # --------------------------------------------------

            print("\n8. Testing key-file changes")

            # Remove all keys from the file.
            write_keys(key_file, [])

            db.proc.send_signal(signal.SIGHUP)

            all_keys_removed = False
            deadline = time.monotonic() + 5

            while time.monotonic() < deadline:

                if not db.alive():
                    break

                status, headers, body = valid_request(
                    db,
                    NEW_KEY
                )

                if status == 401:
                    all_keys_removed = True
                    break

                if status not in (200, 429):
                    break

                time.sleep(0.1)

            check(
                all_keys_removed,
                "Removing all keys and reloading rejects the previous key"
            )

            # --------------------------------------------------
            # 9. Check that credentials are not logged
            # --------------------------------------------------

            print("\n9. Testing credential logging")

            log = db.stderr()

            check(
                OLD_KEY not in log
                and WRONG_KEY not in log
                and NEW_KEY not in log,
                "API keys are not written to server stderr"
            )

            check(
                db.alive(),
                "ForgeDB remains running after security tests"
            )

    check.finish()


if __name__ == "__main__":
    main()
