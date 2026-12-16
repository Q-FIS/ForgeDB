"""forge load: bulk loading from a JSONL file, against the fake server.   (owner: CLI; checks CLI-2)

    python3 tests/blackbox/cli_load_test.py build/debug/forge

Checks (issue CLI-2):
- 2,000 valid chunks load over one kept-alive connection, with stderr progress every 1,000 lines.
- Duplicate IDs, invalid JSON, and blank lines report exact 1-based line numbers and exit 1.
- The stdout JSON summary keeps at most the first 10 errors.
- Empty/blank-only files add 0 and exit 0; unreadable files/servers exit 1; bad CLI syntax exits 2.
"""

import json
import os
import re
import subprocess
import sys
import tempfile

from harness import Check, forgedb, skip


def main() -> None:
    forge = sys.argv[1]
    check = Check()

    def run(*args: str) -> tuple[int, object, str, str]:
        # Allow 300s because fake_server.py hits ~40ms/request TCP Nagle delay in Python.
        r = subprocess.run([forge, *args], capture_output=True, text=True, timeout=300)
        if r.returncode == 77:
            skip("forge is not implemented yet")
        try:
            out = json.loads(r.stdout)
        except ValueError:
            out = None
        return r.returncode, out, r.stdout, r.stderr

    with tempfile.TemporaryDirectory(prefix="forge-cli-load-") as tmp_dir:
        with forgedb("fake", 3) as db:
            p = ["--port", str(db.port)]

            print("2,000 valid chunks")
            valid_file = os.path.join(tmp_dir, "valid_2000.jsonl")
            with open(valid_file, "w", encoding="utf-8") as f:
                for i in range(2000):
                    chunk = {
                        "id": f"chunk:{i}",
                        "doc_id": f"doc:{i // 100}",
                        "text": f"sample text {i}",
                        "vector": [1.0, float(i % 10), 0.5],
                        "meta": {"idx": str(i)},
                    }
                    f.write(json.dumps(chunk) + "\n")

            code, out, raw_out, err = run(*p, "load", valid_file)
            check(code == 0 and len(raw_out.splitlines()) == 1,
                  f"2,000 chunks -> exit 0 and one JSON line (got code={code})")
            check(out == {"added": 2000, "failed": 0, "errors": []},
                  f"2,000 chunks -> added=2000, failed=0, errors=[] (got {out!r})")
            check(re.search(r"loaded 1000 \(\d+/s\)", err) is not None
                  and re.search(r"loaded 2000 \(\d+/s\)", err) is not None,
                  f"stderr shows progress every 1,000 lines (got {err!r})")

            status, health = db.call("GET", "/health")
            check(status == 200 and isinstance(health, dict) and health.get("chunks") == 2000,
                  f"/health reports 2,000 chunks (got {status} {health!r})")

            print("duplicate id, invalid JSON, and empty lines")
            mixed_file = os.path.join(tmp_dir, "mixed.jsonl")
            # Line 2 is intentionally blank to verify empty lines are skipped without shifting line numbers.
            mixed_lines = [
                json.dumps({"id": "mix:1", "doc_id": "d1", "text": "first", "vector": [1, 0, 0]}),
                "",
                "{not valid json",
                json.dumps({"id": "mix:1", "doc_id": "d1", "text": "dup", "vector": [1, 0, 0]}),
                json.dumps({"id": "mix:2", "doc_id": "d1", "text": "second", "vector": [0, 1, 0]}),
            ]
            with open(mixed_file, "w", encoding="utf-8") as f:
                f.write("\n".join(mixed_lines) + "\n")

            code, out, raw_out, _ = run("--host", "127.0.0.1", *p, "load", mixed_file)
            errors = out.get("errors") if isinstance(out, dict) else []
            check(code == 1 and len(raw_out.splitlines()) == 1
                  and isinstance(out, dict) and out.get("added") == 2 and out.get("failed") == 2,
                  f"mixed file -> exit 1, added=2, failed=2 (got code={code} {out!r})")
            check(isinstance(errors, list) and len(errors) == 2
                  and errors[0].get("line") == 3 and errors[0].get("status") == 400 and bool(errors[0].get("error"))
                  and errors[1].get("line") == 4 and errors[1].get("status") == 409 and bool(errors[1].get("error")),
                  f"errors report lines 3 (400) and 4 (409) (got {errors!r})")

            status, health = db.call("GET", "/health")
            check(status == 200 and isinstance(health, dict) and health.get("chunks") == 2002,
                  f"/health reports 2,002 chunks (got {status} {health!r})")

            print("cap errors at first 10")
            many_errors_file = os.path.join(tmp_dir, "many_errors.jsonl")
            with open(many_errors_file, "w", encoding="utf-8") as f:
                for i in range(12):
                    f.write(f"{{bad line {i + 1}\n")

            code, out, _, _ = run(*p, "load", many_errors_file)
            errors = out.get("errors") if isinstance(out, dict) else []
            error_lines = [e.get("line") for e in errors] if isinstance(errors, list) else []
            check(code == 1 and isinstance(out, dict) and out.get("added") == 0
                  and out.get("failed") == 12 and error_lines == list(range(1, 11)),
                  f"12 errors -> failed=12, capped at first 10 lines (got code={code} {out!r})")

            print("empty files")
            empty_file = os.path.join(tmp_dir, "empty.jsonl")
            open(empty_file, "w", encoding="utf-8").close()

            code, out, raw_out, err = run(*p, "load", empty_file)
            check(code == 0 and len(raw_out.splitlines()) == 1
                  and out == {"added": 0, "failed": 0, "errors": []} and err == "",
                  f"empty file -> exit 0, added=0, empty stderr (got code={code} {out!r})")

            blank_file = os.path.join(tmp_dir, "blanks.jsonl")
            with open(blank_file, "w", encoding="utf-8") as f:
                f.write("\n\n\n")

            code, out, _, err = run(*p, "load", blank_file)
            check(code == 0 and out == {"added": 0, "failed": 0, "errors": []} and err == "",
                  f"blank-only file -> exit 0, added=0 (got code={code} {out!r})")

            print("unreadable files and bad CLI syntax")
            code, _, _, err = run(*p, "load", os.path.join(tmp_dir, "missing.jsonl"))
            check(code == 1 and err.strip() != "", f"missing file -> exit 1 with stderr (got {code})")

            # Passing a directory checks that post-open read errors also return exit 1.
            code, _, _, err = run(*p, "load", tmp_dir)
            check(code == 1 and err.strip() != "", f"directory path -> exit 1 with stderr (got {code})")

            for bad_args in (["load"], ["load", valid_file, "extra"], ["load", ""]):
                code, _, _, err = run(*p, *bad_args)
                check(code == 2 and err.strip() != "",
                      f"forge {' '.join(bad_args)} -> exit 2 with stderr (got {code})")

            closed_port = db.port

        print("unreachable server")
        single_file = os.path.join(tmp_dir, "single.jsonl")
        with open(single_file, "w", encoding="utf-8") as f:
            f.write(json.dumps({"id": "unreach:1", "doc_id": "d", "text": "hi", "vector": [1, 0, 0]}) + "\n")

        code, _, _, err = run("--port", str(closed_port), "load", single_file)
        check(code == 1 and err.strip() != "", f"no server listening -> exit 1 with stderr (got {code})")

    check.finish()


if __name__ == "__main__":
    main()
