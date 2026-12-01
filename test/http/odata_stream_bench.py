#!/usr/bin/env python3
"""Large-result-set latency / RSS measurement for the OData streaming path.

Usage:
    python3 test/http/odata_stream_bench.py [duckdb] [odata.duckdb_extension] [rows]

This is a measurement tool, not an assertion test: it prints latency, payload
size and sampled DuckDB RSS so regressions can be compared across builds.
"""
import os
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.request

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
DUCKDB = sys.argv[1] if len(sys.argv) > 1 else os.path.join(REPO, "build/release/duckdb")
EXT = sys.argv[2] if len(sys.argv) > 2 else os.path.join(REPO, "build/release/extension/odata/odata.duckdb_extension")
ROWS = int(sys.argv[3]) if len(sys.argv) > 3 else 200000
PORT = 18110
OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))


def rss_kb(pid):
    try:
        out = subprocess.check_output(["ps", "-o", "rss=", "-p", str(pid)], text=True).strip()
        return int(out.splitlines()[0])
    except Exception:
        return 0


def main():
    statements = [
        f"LOAD '{EXT}'",
        f"CREATE TABLE big AS SELECT i AS id, repeat('x', 64) AS payload FROM range({ROWS}) t(i)",
        "CALL odata_expose('big')",
        f"CALL odata_serve('http://127.0.0.1:{PORT}', token := '')",
    ]
    proc = subprocess.Popen(
        [DUCKDB, "-unsigned"],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        bufsize=1,
    )
    try:
        for statement in statements:
            proc.stdin.write(statement + ";\n")
        proc.stdin.flush()
        time.sleep(0.5)
        for _ in range(100):
            try:
                with OPENER.open(f"http://127.0.0.1:{PORT}/health", timeout=3) as response:
                    if response.status == 200:
                        break
            except Exception:
                pass
            time.sleep(0.15)
        baseline = rss_kb(proc.pid)
        peak = [baseline]
        running = [True]

        def sample():
            while running[0]:
                peak[0] = max(peak[0], rss_kb(proc.pid))
                time.sleep(0.05)

        sampler = threading.Thread(target=sample, daemon=True)
        sampler.start()
        started = time.monotonic()
        with OPENER.open(f"http://127.0.0.1:{PORT}/odata/big", timeout=120) as response:
            body = response.read()
            chunked = response.headers.get("Transfer-Encoding", "").lower() == "chunked"
        elapsed = time.monotonic() - started
        running[0] = False
        sampler.join(timeout=2)
        print(
            f"rows={ROWS} bytes={len(body)} elapsed={elapsed:.3f}s "
            f"throughput={len(body) / max(elapsed, 0.001) / 1048576:.1f} MiB/s "
            f"rss_baseline={baseline} KiB rss_peak={peak[0]} KiB "
            f"rss_delta={peak[0] - baseline} KiB chunked={chunked}"
        )
    finally:
        try:
            proc.stdin.write("CALL odata_stop();\n")
            proc.stdin.flush()
        except Exception:
            pass
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except Exception:
            proc.kill()


if __name__ == "__main__":
    main()
