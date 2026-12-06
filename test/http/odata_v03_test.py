#!/usr/bin/env python3
"""End-to-end tests for v0.3: $expand, rich types, composite keys, $skiptoken.

Usage:
    python3 test/http/odata_v03_test.py [path/to/duckdb] [path/to/odata.duckdb_extension]
"""
import json
import os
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


def start(port, statements):
    proc = subprocess.Popen(
        [DUCKDB, "-unsigned"],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        bufsize=1,
    )
    lines = [f"LOAD '{EXT}'"] + statements + [f"CALL odata_serve('http://127.0.0.1:{port}', token := '')"]
    for line in lines:
        statement = line.strip()
        if statement and not statement.endswith(";"):
            statement += ";"
        proc.stdin.write(statement + "\n")
    proc.stdin.flush()
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        try:
            status, _, _ = request(port, "/health")
            if status == 200:
                return proc
        except Exception:
            pass
        time.sleep(0.15)
    check(f"server on {port} started", False)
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


def request(port, path):
    req = urllib.request.Request(f"http://127.0.0.1:{port}{path}")
    try:
        with HTTP.open(req, timeout=10) as response:
            return response.status, dict(response.headers), response.read().decode()
    except urllib.error.HTTPError as error:
        return error.code, dict(error.headers), error.read().decode()


def get(port, path):
    status, _, body = request(port, path)
    return status, json.loads(body) if status == 200 else body


def test_navigation(port):
    proc = start(
        port,
        [
            "CREATE TABLE customers(id BIGINT PRIMARY KEY, name VARCHAR)",
            "INSERT INTO customers VALUES (1,'Alice'), (2,'Bob')",
            "CREATE TABLE orders(id BIGINT PRIMARY KEY, customer_id BIGINT, total DECIMAL(10,2))",
            "INSERT INTO orders VALUES (10,1,12.50), (11,1,7.25), (12,2,99.00)",
            "CALL odata_expose('customers')",
            "CALL odata_expose('orders')",
            "CALL odata_navigation('orders', 'customer', 'customers', "
            "source_columns := ['customer_id'], target_columns := ['id'], cardinality := 'many-to-one')",
            "CALL odata_navigation('customers', 'orders', 'orders', "
            "source_columns := ['id'], target_columns := ['customer_id'], cardinality := 'one-to-many')",
        ],
    )
    try:
        status, doc = get(port, "/odata/orders?$expand=customer&$orderby=id")
        check("many-to-one expand 200", status == 200, str(doc)[:200])
        rows = doc.get("value", []) if status == 200 else []
        check(
            "many-to-one object with child fields",
            len(rows) == 3 and rows[0]["customer"]["name"] == "Alice" and rows[2]["customer"]["id"] == 2,
            str(rows)[:300],
        )
        check("parent scalar columns retained", all("customer_id" in row for row in rows), str(rows)[:200])

        status, doc = get(port, "/odata/customers?$expand=orders&$orderby=id")
        check("one-to-many expand 200", status == 200, str(doc)[:200])
        rows = doc.get("value", []) if status == 200 else []
        check(
            "one-to-many array with child objects",
            len(rows) == 2 and [o["id"] for o in rows[0]["orders"]] == [10, 11] and len(rows[1]["orders"]) == 1,
            str(rows)[:300],
        )

        status, doc = get(port, "/odata/orders?$select=id,customer/name&$expand=customer&$orderby=id")
        rows = doc.get("value", []) if status == 200 else []
        check(
            "nested $select on expanded property",
            status == 200 and set(rows[0]) == {"id", "customer"} and set(rows[0]["customer"]) == {"name"},
            str(rows)[:200],
        )

        status, doc = get(port, "/odata/orders(10)?$expand=customer")
        check(
            "key lookup with expand", status == 200 and doc.get("customer", {}).get("name") == "Alice", str(doc)[:200]
        )

        status, _, body = request(port, "/odata/$metadata")
        check(
            "$metadata declares NavigationProperty",
            status == 200 and 'NavigationProperty Name="customer"' in body and 'Collection(DuckDB.orders)' in body,
            body[:400],
        )

        status, body = get(port, "/odata/orders?$expand=customer/orders")
        check("nested expand rejected by depth limit", status == 400, str(body)[:200])
        status, body = get(port, "/odata/orders?$expand=missing")
        check("unknown navigation rejected", status == 400, str(body)[:200])
    finally:
        stop(proc)


def test_nested_navigation(port):
    statements = [
        "CREATE TABLE regions(id BIGINT PRIMARY KEY, name VARCHAR)",
        "INSERT INTO regions VALUES (1,'EU'), (2,'US')",
        "CREATE TABLE customers(id BIGINT PRIMARY KEY, name VARCHAR, region_id BIGINT)",
        "INSERT INTO customers VALUES (1,'Alice',1), (2,'Bob',2)",
        "CREATE TABLE orders(id BIGINT PRIMARY KEY, customer_id BIGINT, total DECIMAL(10,2))",
        "INSERT INTO orders VALUES (10,1,12.50), (11,2,99.00)",
        "CREATE TABLE items(id BIGINT PRIMARY KEY, order_id BIGINT, sku VARCHAR)",
        "INSERT INTO items VALUES (100,10,'A'), (101,10,'B'), (102,11,'C')",
        "CALL odata_expose('regions')",
        "CALL odata_expose('customers')",
        "CALL odata_expose('orders')",
        "CALL odata_expose('items')",
        "CALL odata_navigation('customers', 'region', 'regions', "
        "source_columns := ['region_id'], target_columns := ['id'], cardinality := 'many-to-one')",
        "CALL odata_navigation('orders', 'customer', 'customers', "
        "source_columns := ['customer_id'], target_columns := ['id'], cardinality := 'many-to-one')",
        "CALL odata_navigation('customers', 'orders', 'orders', "
        "source_columns := ['id'], target_columns := ['customer_id'], cardinality := 'one-to-many')",
        "CALL odata_navigation('orders', 'items', 'items', "
        "source_columns := ['id'], target_columns := ['order_id'], cardinality := 'one-to-many')",
        "SET odata_max_expand_depth = 2",
    ]
    proc = start(port, statements)
    try:
        status, doc = get(port, "/odata/orders?$expand=customer($expand=region)&$orderby=id")
        rows = doc.get("value", []) if status == 200 else []
        check(
            "nested many-to-one expand",
            status == 200
            and rows[0]["customer"]["region"]["name"] == "EU"
            and rows[1]["customer"]["region"]["name"] == "US",
            str(doc)[:400],
        )

        status, doc = get(port, "/odata/orders?$expand=customer/region&$orderby=id")
        rows = doc.get("value", []) if status == 200 else []
        check(
            "path-style nested expand",
            status == 200 and rows[0]["customer"]["region"]["name"] == "EU",
            str(doc)[:300],
        )

        status, doc = get(port, "/odata/customers?$expand=orders($expand=items)&$orderby=id")
        rows = doc.get("value", []) if status == 200 else []
        check(
            "nested collection expand",
            status == 200
            and [item["sku"] for item in rows[0]["orders"][0]["items"]] == ["A", "B"]
            and len(rows[1]["orders"][0]["items"]) == 1,
            str(doc)[:500],
        )

        status, doc = get(
            port,
            "/odata/orders?$select=id,customer/name,customer/region/name&$expand=customer($expand=region)&$orderby=id",
        )
        rows = doc.get("value", []) if status == 200 else []
        check(
            "deep nested $select",
            status == 200
            and set(rows[0]) == {"id", "customer"}
            and set(rows[0]["customer"]) == {"name", "region"}
            and set(rows[0]["customer"]["region"]) == {"name"},
            str(doc)[:400],
        )

        status, doc = get(port, "/odata/orders(10)?$expand=customer($expand=region)")
        check(
            "key lookup with nested expand",
            status == 200 and doc.get("customer", {}).get("region", {}).get("name") == "EU",
            str(doc)[:300],
        )

        status, body = get(port, "/odata/orders?$expand=customer($expand=region($expand=deep))")
        check("depth limit still enforced", status == 400, str(body)[:200])
    finally:
        stop(proc)


def test_rich_types(port):
    proc = start(
        port,
        [
            "CREATE TABLE rich(id BIGINT PRIMARY KEY, tags VARCHAR[], arr INTEGER[3], "
            "meta STRUCT(a INTEGER, b VARCHAR), m MAP(VARCHAR, INTEGER), "
            "u UNION(i INTEGER, s VARCHAR), j JSON, iv INTERVAL, huge HUGEINT)",
            "INSERT INTO rich VALUES (1, ['x','y'], [4,5,6], {'a': 7, 'b': 'z'}, MAP(['k'],[9]), "
            "union_value(i := 5), '{\"raw\":true}', INTERVAL '1 day 02:00:00', 12345678901234567890)",
            "CALL odata_expose('rich')",
        ],
    )
    try:
        status, doc = get(port, "/odata/rich(1)")
        check("rich type row 200", status == 200, str(doc)[:300])
        row = doc if status == 200 else {}
        check("LIST -> JSON array", row.get("tags") == ["x", "y"], str(row.get("tags")))
        check("ARRAY -> JSON array", row.get("arr") == [4, 5, 6], str(row.get("arr")))
        check("STRUCT -> JSON object", row.get("meta") == {"a": 7, "b": "z"}, str(row.get("meta")))
        check("UNION -> tagged object", row.get("u") == {"$type": "i", "value": 5}, str(row.get("u")))
        check("MAP -> key/value pairs", row.get("m") == [{"key": "k", "value": 9}], str(row.get("m")))
        check("JSON -> raw JSON", row.get("j") == {"raw": True}, str(row.get("j")))
        check("INTERVAL -> string", isinstance(row.get("iv"), str) and "day" in row["iv"], str(row.get("iv")))
        check("HUGEINT keeps precision", str(row.get("huge")) == "12345678901234567890", str(row.get("huge")))
        status, body = get(port, "/odata/rich?$filter=meta%20eq%20%27z%27")
        check("complex property rejected in $filter", status == 400, str(body)[:200])
    finally:
        stop(proc)


def test_composite_keys(port):
    proc = start(
        port,
        [
            "CREATE TABLE pair(id BIGINT, tenant VARCHAR, val VARCHAR, PRIMARY KEY (id, tenant))",
            "INSERT INTO pair VALUES (1,'A','alpha'), (1,'B','beta')",
            "CALL odata_expose('pair')",
            "CALL odata_entity('pair', keys := ['id','tenant'])",
        ],
    )
    try:
        status, doc = get(port, "/odata/pair(1,'A')")
        check("positional composite key", status == 200 and doc.get("val") == "alpha", str(doc)[:200])
        quoted = "/odata/pair(id=1,tenant='B')"
        status, doc = get(port, urllib.parse.quote(quoted, safe="/()=',"))
        check("named composite key", status == 200 and doc.get("val") == "beta", str(doc)[:200])
        status, body = get(port, "/odata/pair(1)")
        check("partial composite key rejected", status == 400, str(body)[:200])
    finally:
        stop(proc)


def test_skiptoken(port):
    proc = start(
        port,
        [
            "CREATE TABLE seq(id BIGINT PRIMARY KEY, label VARCHAR)",
            "INSERT INTO seq SELECT i, 'row-' || i FROM range(1,8) t(i)",
            "CALL odata_expose('seq')",
            "SET odata_page_size = 2",
        ],
    )
    try:
        status, doc = get(port, "/odata/seq")
        check("first page 200", status == 200 and len(doc.get("value", [])) == 2, str(doc)[:200])
        first_link = doc.get("@odata.nextLink", "")
        check("nextLink uses $skiptoken", "$skiptoken=" in first_link, first_link)
        seen = [row["id"] for row in doc["value"]]
        link = first_link
        for _ in range(10):
            if not link:
                break
            status, doc = get(port, link)
            if status != 200:
                check("paging request 200", False, str(doc)[:200])
                break
            seen += [row["id"] for row in doc["value"]]
            link = doc.get("@odata.nextLink", "")
        check("cursor paging visits every row once", seen == [1, 2, 3, 4, 5, 6, 7], str(seen))

        status, doc = get(port, "/odata/seq?$orderby=id%20desc")
        seen_desc = [row["id"] for row in doc.get("value", [])]
        link = doc.get("@odata.nextLink", "")
        for _ in range(10):
            if not link:
                break
            status, doc = get(port, link)
            seen_desc += [row["id"] for row in doc.get("value", [])]
            link = doc.get("@odata.nextLink", "")
        check("descending cursor paging", seen_desc == [7, 6, 5, 4, 3, 2, 1], str(seen_desc))
    finally:
        stop(proc)


def main():
    test_navigation(18120)
    test_nested_navigation(18125)
    test_rich_types(18121)
    test_composite_keys(18122)
    test_skiptoken(18123)
    if failures:
        print(f"\n{len(failures)} v0.3 test(s) failed: {failures}")
        sys.exit(1)
    print("\nall v0.3 HTTP tests passed")


if __name__ == "__main__":
    main()
