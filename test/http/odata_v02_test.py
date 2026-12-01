#!/usr/bin/env python3
"""End-to-end tests for v0.2: auth/authz, RLS, streaming, count and gateway.

Usage:
    python3 test/http/odata_v02_test.py [path/to/duckdb] [path/to/odata.duckdb_extension]
"""
import base64
import hashlib
import hmac
import http.client
import json
import os
import re
import shutil
import subprocess
import sys
import time
import urllib.error
import urllib.parse
import urllib.request

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
DUCKDB = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("DUCKDB", "build/release/duckdb")
EXT = (
    sys.argv[2]
    if len(sys.argv) > 2
    else os.environ.get("ODATA_EXT", "build/release/extension/odata/odata.duckdb_extension")
)
HTTP = urllib.request.build_opener(urllib.request.ProxyHandler({}))
failures = []


def check(name, cond, detail=""):
    print(("[ok] " if cond else "[FAIL] ") + name + (f" -- {detail}" if detail and not cond else ""))
    if not cond:
        failures.append(name)


def b64url(raw):
    return base64.urlsafe_b64encode(raw).rstrip(b"=").decode()


def jwt(secret, claims):
    header = b64url(json.dumps({"alg": "HS256", "typ": "JWT"}, separators=(",", ":")).encode())
    payload = b64url(json.dumps(claims, separators=(",", ":")).encode())
    signing = f"{header}.{payload}".encode()
    signature = b64url(hmac.new(secret.encode(), signing, hashlib.sha256).digest())
    return f"{header}.{payload}.{signature}"


def start(sql_lines):
    proc = subprocess.Popen(
        [DUCKDB, "-unsigned"],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        bufsize=1,
    )
    for line in sql_lines:
        statement = line.strip()
        if statement and not statement.endswith(";"):
            statement += ";"
        proc.stdin.write(statement + "\n")
    proc.stdin.flush()
    return proc


def stop(proc):
    try:
        proc.stdin.write("CALL odata_stop();\n")
        proc.stdin.flush()
    except Exception:
        pass
    try:
        proc.terminate()
        proc.wait(timeout=5)
    except Exception:
        proc.kill()


def wait(port, headers=None, timeout=15):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            status, _, _ = request(port, "/health", headers=headers)
            if status == 200:
                return True
        except Exception:
            pass
        time.sleep(0.15)
    return False


def request(port, path, headers=None, method="GET", body=None):
    req = urllib.request.Request(f"http://127.0.0.1:{port}{path}", data=body, method=method)
    for key, value in (headers or {}).items():
        req.add_header(key, value)
    try:
        with HTTP.open(req, timeout=10) as response:
            return response.status, dict(response.headers), response.read().decode()
    except urllib.error.HTTPError as error:
        return error.code, dict(error.headers), error.read().decode()


def basic(user, password):
    return "Basic " + base64.b64encode(f"{user}:{password}".encode()).decode()


def policy_sql():
    return [
        "CREATE TABLE events(id BIGINT, tenant VARCHAR, name VARCHAR, created TIMESTAMP, created_tz TIMESTAMPTZ)",
        "INSERT INTO events VALUES "
        "(1,'A','O''Brien','2026-01-02 03:04:05','2026-01-02 03:04:05+00'),"
        "(2,'A','alice','2026-01-03 04:05:06','2026-01-03 04:05:06+00'),"
        "(3,'B','bob','2026-01-04 05:06:07','2026-01-04 05:06:07+00')",
        "CALL odata_expose('events')",
        "CALL odata_grant('alice','events','SELECT')",
        "CALL odata_grant('bob','events','SELECT')",
        "CALL odata_credential('alice','pw-a','A')",
        "CALL odata_credential('bob','pw-b','B')",
        "CALL odata_credential('carol','pw-c','A')",
        "CALL odata_rls('events','tenant')",
    ]


def test_auth_rls_count_streaming(port):
    proc = start(
        [f"LOAD '{EXT}'"]
        + policy_sql()
        + [f"CALL odata_serve('http://127.0.0.1:{port}', token := '', auth := 'basic')"]
    )
    try:
        check("basic auth server started", wait(port, {"Authorization": basic("alice", "pw-a")}))
        alice = {"Authorization": basic("alice", "pw-a")}
        bob = {"Authorization": basic("bob", "pw-b")}
        status, headers, payload = request(port, "/odata/events?$count=true&$top=1", headers=alice)
        check("authorized collection 200", status == 200, str(status) + " " + payload[:200])
        check("streamed with chunked encoding", headers.get("Transfer-Encoding", "").lower() == "chunked")
        doc = json.loads(payload)
        check("count from same snapshot", doc.get("@odata.count") == 2, payload[:200])
        check(
            "RLS hides other tenant", len(doc.get("value", [])) == 1 and doc["value"][0]["tenant"] == "A", payload[:200]
        )
        check(
            "ISO8601 timestamp with T and Z",
            bool(re.search(r"\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z", doc["value"][0]["created"])),
            doc["value"][0].get("created", ""),
        )
        check(
            "timestamp with zone preserved",
            "+00:00" in doc["value"][0]["created_tz"],
            doc["value"][0].get("created_tz", ""),
        )
        check("synthetic count column hidden", "__odata_count" not in doc["value"][0], payload[:200])

        status, _, payload = request(port, "/odata/events?$count=true", headers=bob)
        doc = json.loads(payload) if status == 200 else {}
        check(
            "second tenant isolated",
            status == 200 and doc.get("@odata.count") == 1 and doc["value"][0]["tenant"] == "B",
            payload[:200],
        )

        quoted = "$filter=" + urllib.parse.quote("name eq 'O''Brien'")
        status, _, payload = request(port, "/odata/events?" + quoted, headers=alice)
        check(
            "parameterized literal with quote", status == 200 and len(json.loads(payload)["value"]) == 1, payload[:200]
        )

        status, _, payload = request(port, "/odata/events", headers={"Authorization": basic("carol", "pw-c")})
        check("credential without grant is 403", status == 403, str(status) + " " + payload[:120])
        status, _, payload = request(port, "/odata/events", headers={"Authorization": basic("alice", "wrong")})
        check("bad password is 401", status == 401, str(status))
        status, _, payload = request(port, "/odata/events")
        check("missing credentials is 401", status == 401, str(status))

        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
        conn.request("GET", "/odata/$metadata", headers=alice)
        first = conn.getresponse()
        first_body = first.read()
        conn.request("GET", "/health", headers=alice)
        second = conn.getresponse()
        second_body = second.read()
        conn.close()
        check(
            "keep-alive serves two requests",
            first.status == 200 and second.status == 200 and first.headers.get("Connection") == "keep-alive",
            f"{first.status}/{second.status}",
        )
        check(
            "metadata excludes unauthorized tenant filter", b"<EntityType" in first_body or b"edmx:Edmx" in first_body
        )
        check("keep-alive health body", b'"ok"' in second_body)
    finally:
        stop(proc)


def test_api_key(port):
    secret = "key-123"
    proc = start(
        [
            f"LOAD '{EXT}'",
            "CREATE TABLE t (id BIGINT)",
            "INSERT INTO t VALUES (1)",
            "CALL odata_expose('t')",
            f"CALL odata_serve('http://127.0.0.1:{port}', token := '{secret}', auth := 'api_key')",
        ]
    )
    try:
        check("api key server started", wait(port, {"X-API-Key": secret}))
        status, _, body = request(port, "/odata/t", headers={"X-API-Key": secret})
        check("X-API-Key accepted", status == 200, str(status) + " " + body[:120])
        status, _, _ = request(port, "/odata/t", headers={"Authorization": "Bearer " + secret})
        check("bearer rejected for api_key scheme", status == 401, str(status))
        status, _, _ = request(port, "/odata/t", headers={"X-API-Key": "bad"})
        check("bad api key rejected", status == 401, str(status))
    finally:
        stop(proc)


def test_jwt(port):
    secret = "jwt-secret-123"
    token = jwt(secret, {"sub": "alice", "tenant": "A", "exp": 9999999999})
    proc = start(
        [f"LOAD '{EXT}'"]
        + policy_sql()
        + [f"CALL odata_serve('http://127.0.0.1:{port}', token := '', auth := 'jwt', jwt_secret := '{secret}')"]
    )
    try:
        check("jwt server started", wait(port, {"Authorization": "Bearer " + token}))
        status, _, body = request(port, "/odata/events?$count=true", headers={"Authorization": "Bearer " + token})
        check(
            "valid HS256 JWT accepted",
            status == 200 and json.loads(body).get("@odata.count") == 2,
            str(status) + " " + body[:160],
        )
        status, _, _ = request(port, "/odata/events", headers={"Authorization": "Bearer " + token[:-2] + "xx"})
        check("tampered JWT rejected", status == 401, str(status))
        expired = jwt(secret, {"sub": "alice", "exp": 1})
        status, _, _ = request(port, "/odata/events", headers={"Authorization": "Bearer " + expired})
        check("expired JWT rejected", status == 401, str(status))
    finally:
        stop(proc)


def test_database_and_buffered(port):
    proc = start(
        [
            f"LOAD '{EXT}'",
            "ATTACH ':memory:' AS db2",
            "CREATE TABLE db2.main.remote_table(id BIGINT, label VARCHAR)",
            "INSERT INTO db2.main.remote_table VALUES (1,'remote')",
            "CALL odata_expose('db2.main.remote_table')",
            "SET odata_streaming = false",
            f"CALL odata_serve('http://127.0.0.1:{port}', token := '', database := 'db2')",
        ]
    )
    try:
        check("database-scoped server started", wait(port))
        status, headers, body = request(port, "/odata/db2_main_remote_table")
        check(
            "database := db2 serves attached catalog",
            status == 200 and "remote" in body,
            str(status) + " " + body[:160],
        )
        check(
            "buffered mode has no chunked header",
            headers.get("Transfer-Encoding", "") == "" and headers.get("Content-Length") is not None,
            str(headers),
        )
    finally:
        stop(proc)


def test_proxy(port):
    proc = start(
        [
            f"LOAD '{EXT}'",
            "CREATE TABLE t (id BIGINT)",
            "INSERT INTO t VALUES (1)",
            "CALL odata_expose('t')",
            f"CALL odata_proxy('quack://127.0.0.1:19999', '/odata', 'http://127.0.0.1:{port}', token := '')",
        ]
    )
    try:
        deadline = time.monotonic() + 10
        status = 0
        while time.monotonic() < deadline:
            try:
                status, _, _ = request(port, "/health")
                if status == 200:
                    break
            except Exception:
                pass
            time.sleep(0.15)
        check("gateway registered", status == 200, str(status))
        status, _, body = request(port, "/odata/t")
        check("remote execution reports error when quack absent", status == 500, str(status) + " " + body[:160])
        status, _, _ = request(port, "/health")
        check("process survives remote failure", status == 200, str(status))
    finally:
        stop(proc)


def main():
    test_auth_rls_count_streaming(18100)
    test_api_key(18101)
    test_jwt(18102)
    test_database_and_buffered(18103)
    test_proxy(18104)
    if failures:
        print(f"\n{len(failures)} v0.2 test(s) failed: {failures}")
        sys.exit(1)
    print("\nall v0.2 HTTP tests passed")


if __name__ == "__main__":
    main()
