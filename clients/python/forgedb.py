"""Zero-dependency Python client for ForgeDB using the standard library."""

# Enable postponed evaluation of type annotations across Python versions.
from __future__ import annotations

# Standard library HTTP/1.1 client for persistent connections to ForgeDB.
import http.client

# Standard library JSON serializer/deserializer for request and response payloads.
import json

# Standard library URL utilities for percent-encoding chunk IDs in URL paths.
import urllib.parse

# Type hints for arbitrary values and vector iterables (list, tuple, NumPy array, etc.).
from typing import Any, Iterable

# Exceptions that indicate an existing keep-alive connection was closed or left unusable.
_RECONNECT_ERRORS = (
    http.client.RemoteDisconnected,  # Server closed the socket before sending a response.
    ConnectionResetError,            # Peer sent a TCP RST on the socket.
    BrokenPipeError,                 # Writing to a socket already closed by the server.
    ConnectionAbortedError,          # Local/peer connection abort on the open socket.
    http.client.CannotSendRequest,   # HTTPConnection left in a non-idle state after an error.
    http.client.ResponseNotReady,    # HTTPConnection state mismatch requiring a fresh socket.
)


class ForgeError(Exception):
    """Represents an error returned by the ForgeDB server."""

    def __init__(self, status: int, message: str) -> None:
        """Initializes the exception with HTTP status code and message."""
        # Store the HTTP status code (e.g., 400, 404, 500) on the exception.
        self.status = status
        # Store the human-readable error message from the server or fallback text.
        self.message = message
        # Pass the message to the base Exception class so str(err) shows it.
        super().__init__(message)


class AlreadyExists(ForgeError):
    """Raised when a chunk with the same ID already exists (HTTP 409)."""


class ForgeDB:
    """HTTP/1.1 keep-alive client for a ForgeDB server."""

    def __init__(
        self,
        host: str = "127.0.0.1",  # Server hostname or IP address (defaults to localhost).
        port: int = 8080,         # Server TCP port (defaults to ForgeDB's default 8080).
        timeout: float = 10.0,    # Socket timeout in seconds for connect/read/write.
    ) -> None:
        """Initializes a client configured for the given ForgeDB host and port."""
        # Save the target host so we can reconnect later if needed.
        self.host = host
        # Save the target port so we can reconnect later if needed.
        self.port = port
        # Save the socket timeout for initial and reconnected HTTPConnection instances.
        self.timeout = timeout
        # Create one reusable HTTP/1.1 connection (does not open a TCP socket until first request).
        self._conn = http.client.HTTPConnection(self.host, self.port, timeout=self.timeout)

    def __enter__(self) -> ForgeDB:
        """Enters the runtime context and returns this client."""
        # Return self so callers can write `with ForgeDB(...) as db:`.
        return self

    def __exit__(self, exc_type: Any, exc_val: Any, exc_tb: Any) -> None:
        """Exits the runtime context and closes the underlying HTTP connection."""
        # Always close the persistent TCP connection when leaving the `with` block.
        self.close()

    def close(self) -> None:
        """Closes the underlying HTTP connection if open."""
        # Close the socket and reset HTTPConnection state to idle.
        self._conn.close()

    def _reconnect(self) -> None:
        """Closes and resets the underlying HTTP connection."""
        # Discard the stale or broken socket and clear internal http.client state.
        self._conn.close()
        # Construct a fresh HTTPConnection bound to the same host, port, and timeout.
        self._conn = http.client.HTTPConnection(self.host, self.port, timeout=self.timeout)

    def _request(self, method: str, path: str, body: dict[str, Any] | None = None) -> tuple[int, Any]:
        """Sends an HTTP request and returns (status, decoded_json_or_raw).

        Reuses the persistent HTTP/1.1 connection and reconnects once if the
        server closed an existing connection between requests.
        """
        # Default to no request body (e.g., for GET /health or GET /v1/chunks/{id}).
        payload: bytes | None = None
        # Start with empty headers; http.client adds Host and Content-Length automatically.
        headers: dict[str, str] = {}
        # When a JSON body dict is provided, serialize it to UTF-8 bytes and set Content-Type.
        if body is not None:
            # Encode non-ASCII characters (like '₹') directly as UTF-8 JSON.
            payload = json.dumps(body, ensure_ascii=False).encode("utf-8")
            # Tell ForgeDB the request body is JSON as required by docs/API.md.
            headers["Content-Type"] = "application/json"

        # Check whether we are reusing an already-open socket from an earlier request.
        had_connection = self._conn.sock is not None
        # Allow 1 retry only if we were reusing an existing connection that may have gone stale.
        max_attempts = 2 if had_connection else 1

        # Send the request, reconnecting once if the server closed the idle socket.
        for attempt in range(max_attempts):
            try:
                # Write the HTTP/1.1 request line, headers, and optional JSON payload.
                self._conn.request(method, path, body=payload, headers=headers)
                # Read the HTTP response status line and headers.
                resp = self._conn.getresponse()
                # Fully read the response body so the keep-alive socket stays ready for reuse.
                raw = resp.read()
                # Request succeeded at the transport level; exit the retry loop.
                break
            except _RECONNECT_ERRORS:
                # Close the dead connection and prepare a fresh HTTPConnection.
                self._reconnect()
                # If we have exhausted our single allowed reconnect, re-raise the error.
                if attempt + 1 >= max_attempts:
                    raise

        # Decode the raw response bytes as UTF-8, replacing any invalid byte sequences safely.
        text = raw.decode("utf-8", errors="replace")
        # Attempt to parse the response text as JSON; leave as None if empty or non-JSON.
        parsed: Any = None
        if text:
            try:
                # Parse JSON body into Python dicts/lists/primitives.
                parsed = json.loads(text)
            except json.JSONDecodeError:
                # Non-JSON bodies (e.g., plain-text 500 errors) keep parsed=None.
                parsed = None

        # Any 2xx HTTP status indicates success.
        if 200 <= resp.status < 300:
            # Guard against unexpected non-JSON 2xx responses.
            if parsed is None:
                raise ForgeError(resp.status, f"invalid JSON response: {text}")
            # Return HTTP status code and decoded JSON body.
            return resp.status, parsed

        # Extract the error message from ForgeDB's `{"error": "..."}` JSON format when present.
        if isinstance(parsed, dict) and "error" in parsed:
            message = str(parsed["error"])
        # Fall back to raw response text if the server returned non-JSON error text.
        elif text.strip():
            message = text.strip()
        # Final fallback to HTTP reason phrase or status code if the body was empty.
        else:
            message = resp.reason or f"HTTP {resp.status}"

        # Map HTTP 409 Conflict specifically to AlreadyExists (subclass of ForgeError).
        if resp.status == 409:
            raise AlreadyExists(resp.status, message)
        # Raise ForgeError for every other non-2xx HTTP status (400, 404, 405, 500, etc.).
        raise ForgeError(resp.status, message)

    def health(self) -> dict[str, Any]:
        """Checks server health and returns status, chunk count, and dimension."""
        # Send GET /health and return the parsed JSON dictionary.
        _, data = self._request("GET", "/health")
        return data

    def put(
        self,
        id: str,                             # Unique chunk ID.
        doc_id: str,                         # Parent document ID.
        text: str,                           # Chunk text content.
        vector: Iterable[float],             # Embedding vector (list, tuple, NumPy array, etc.).
        meta: dict[str, str] | None = None,  # Optional string-to-string metadata dictionary.
    ) -> int:
        """Inserts a chunk into ForgeDB and returns its assigned row index."""
        # Build the chunk payload expected by POST /v1/chunks.
        payload: dict[str, Any] = {
            "id": id,
            "doc_id": doc_id,
            "text": text,
            # Convert every vector element with float() so NumPy scalars/arrays work without importing numpy.
            "vector": [float(x) for x in vector],
        }
        # Include metadata only when provided (server defaults missing meta to {}).
        if meta is not None:
            payload["meta"] = meta

        # Send POST /v1/chunks and return the assigned 0-based row integer.
        _, data = self._request("POST", "/v1/chunks", payload)
        return int(data["row"])

    def get(self, id: str) -> dict[str, Any] | None:
        """Retrieves a chunk by ID, or returns None if not found (HTTP 404)."""
        # Percent-encode all reserved characters including '/' and ':' (safe="") for the URL path segment.
        encoded_id = urllib.parse.quote(id, safe="")
        try:
            # Fetch the stored chunk JSON from GET /v1/chunks/{id}.
            _, data = self._request("GET", f"/v1/chunks/{encoded_id}")
        except ForgeError as exc:
            # Return None instead of raising when the chunk ID does not exist (HTTP 404).
            if exc.status == 404:
                return None
            # Propagate all other server errors (e.g., 400 or 500).
            raise
        # Return the retrieved chunk dictionary.
        return data

    def search(
        self,
        vector: Iterable[float] | None = None,  # Query vector for vector or hybrid search.
        text: str | None = None,                # Query text for keyword or hybrid search.
        k: int = 10,                            # Maximum number of hits to return (1..1000).
        mode: str | None = None,                # Search mode: "vector", "keyword", "hybrid", or None (auto).
        doc_id: str | None = None,              # Optional filter restricting hits to one doc_id.
        meta: dict[str, str] | None = None,     # Optional filter requiring all key/value metadata pairs to match.
    ) -> list[dict[str, Any]]:
        """Searches ForgeDB by vector, keyword, or hybrid mode and returns hits."""
        # When mode is omitted, match `forge search` behavior: hybrid if both, else whichever was given.
        if mode is None:
            if vector is not None and text is not None:
                mode = "hybrid"
            elif text is not None:
                mode = "keyword"
            else:
                mode = "vector"

        # Start building the POST /v1/search request JSON.
        payload: dict[str, Any] = {
            "mode": mode,
            "k": k,
        }
        # Convert and attach the query vector if provided.
        if vector is not None:
            payload["vector"] = [float(x) for x in vector]
        # Attach the query text if provided.
        if text is not None:
            payload["text"] = text

        # Build the optional filter object only with fields the caller supplied.
        flt: dict[str, Any] = {}
        if doc_id is not None:
            flt["doc_id"] = doc_id
        if meta is not None:
            flt["meta"] = meta
        # Only add "filter" to the payload if at least one filter criterion is set.
        if flt:
            payload["filter"] = flt

        # Execute POST /v1/search and return the list of matching hit dictionaries.
        _, data = self._request("POST", "/v1/search", payload)
        return data["hits"]
