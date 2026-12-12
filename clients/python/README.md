# The Python client (CLI-3)

`forgedb.py` is a lightweight client for ForgeDB built exclusively with Python's
standard library (`http.client`, `json`, `urllib.parse`), so you can `import forgedb`
without installing third-party dependencies.

## Setup

Add `clients/python` to `PYTHONPATH` (or copy `forgedb.py` into your project):

```bash
PYTHONPATH=clients/python python3 your_script.py
```

## Usage example

```python
from forgedb import AlreadyExists, ForgeDB, ForgeError

with ForgeDB(host="127.0.0.1", port=8080, timeout=10.0) as db:
    # Check server status
    info = db.health()
    print("Server:", info)  # {"status": "ok", "chunks": 0, "dim": 4}

    # Add chunks (vector can be a list, tuple, or NumPy array)
    try:
        row = db.put(
            id="infosys_ar_fy2025:p12:c0003",
            doc_id="infosys_ar_fy2025",
            text="Revenue rose to ₹1,45,000 crore in FY2025.",
            vector=[1.0, 0.0, 0.0, 0.0],
            meta={"company": "infosys", "fy": "FY2025"},
        )
        print("Inserted at row:", row)
    except AlreadyExists as err:
        print(f"Chunk already exists (HTTP {err.status}): {err.message}")

    # Fetch a chunk by ID (returns None if not found)
    chunk = db.get("infosys_ar_fy2025:p12:c0003")
    if chunk is not None:
        print("Fetched chunk:", chunk["text"])

    # Search: mode is chosen automatically when mode=None
    #   vector only -> "vector"
    #   text only   -> "keyword"
    #   both        -> "hybrid"
    hits = db.search(
        vector=[1.0, 0.0, 0.0, 0.0],
        text="revenue FY2025",
        k=5,
        doc_id="infosys_ar_fy2025",
        meta={"fy": "FY2025"},
    )
    for hit in hits:
        print(hit["id"], hit["score"], hit["text"])
```

## Error handling & connection behavior

- All non-2xx server responses raise `ForgeError` with `.status` (`int`) and `.message` (`str`).
- HTTP `409` (duplicate chunk ID) raises `AlreadyExists`, a subclass of `ForgeError`.
- `get(id)` returns `None` on HTTP `404` instead of raising.
- `ForgeDB` reuses a single keep-alive `http.client.HTTPConnection` across calls and automatically reconnects once if the server closes the connection between requests.
