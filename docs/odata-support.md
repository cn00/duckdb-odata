# duckdb-odata — OData support matrix (v0.1)

What a client can rely on in the current version, and what is staged.

## Service & discovery

| Endpoint | Status |
| --- | --- |
| `GET /health` | ✅ `{"status":"ok"}` |
| `GET /odata` (service document) | ✅ lists exposed entity sets |
| `GET /odata/$metadata` | ✅ generated EDMX/CSDL XML from the live DuckDB catalog |
| `$metadata` entity types, keys, properties | ✅ scalar properties; complex types skipped with `Edm.String` fallback in XML (not projected) |

## Entity access

| Operation | Status |
| --- | --- |
| `GET /odata/{entity}` (collection) | ✅ |
| `GET /odata/{entity}({key})` single entity | ✅ single-key lookups |
| Compound keys | ⏳ v0.2 |
| Navigation properties / `$expand` | ⏳ v0.3 |
| CRUD (POST/PATCH/DELETE) | ✅ opt-in with `read_only := false`; see [writes.md](writes.md) |

## Query options

| Option | Status | Notes |
| --- | --- | --- |
| `$select=id,name` | ✅ | validated against the catalog |
| `$filter` | ✅ | operators below |
| `$orderby=name desc,id asc` | ✅ | direction keywords `asc`/`desc` |
| `$top=n` | ✅ | capped by `odata_max_top` |
| `$skip=n` | ✅ | |
| `$count=true` | ✅ | window `COUNT(*) OVER ()` in the data query (one snapshot) |
| `$format=json` | ✅ tolerated | others rejected with 400 |
| `$expand`, `$search`, `$apply`, `$skiptoken`, … | ❌ 400 | staged |
| `@odata.nextLink` pagination | ✅ | `odata_page_size` server-driven paging |

## `$filter` grammar

v0.1 comparisons: `eq ne gt ge lt le`, boolean `and or not`, parentheses,
plus function-call syntax resolved against a small whitelist:

`contains` `startswith` `endswith` `tolower` `toupper` `length` `substring`
`concat` `indexof` `trim` `year` `month` `day` `hour` `minute` `second` `now`
`round` `floor` `ceiling` `abs`

Examples:

```
$filter=age gt 30
$filter=active eq true and (city eq 'Berlin' or city eq 'Paris')
$filter=contains(name,'Ali')
$filter=not (total lt 100)
```

Literals: integers, floats, `'single-quoted strings'`, `true/false`, `null`
(`eq null` compiles to `IS NULL`; `ne null` to `IS NOT NULL`). String literals
compared against numeric/date columns are cast explicitly so DuckDB binds the
comparison correctly.

Anything outside this grammar is rejected with 400 — no expression text is
ever concatenated into SQL.

## Types

DuckDB → EDM mapping (see `src/metadata/edm_model.*`):

| DuckDB | EDM |
| --- | --- |
| BOOLEAN | Edm.Boolean |
| TINYINT | Edm.SByte |
| SMALLINT | Edm.Int16 |
| INTEGER | Edm.Int32 |
| BIGINT | Edm.Int64 |
| HUGEINT/unsigned ints | Edm.Decimal (raw digits) |
| FLOAT/REAL | Edm.Single |
| DOUBLE | Edm.Double |
| DECIMAL/NUMERIC | Edm.Decimal |
| VARCHAR/TEXT/CHAR | Edm.String |
| DATE | Edm.Date |
| TIME | Edm.TimeOfDay |
| TIMESTAMP / TIMESTAMPTZ | Edm.DateTimeOffset |
| UUID | Edm.Guid |
| BLOB/BINARY | Edm.Binary (base64) |
| LIST/STRUCT/MAP/UNION/JSON/… | not projected in v0.1 |

## Conventions

- Entity set name defaults to the DuckDB table name; keys come from
  `odata_entity(...)` or the catalog (single PK), falling back to the first
  column for keyless tables.
- Schema-qualified exposure: `CALL odata_expose('sales.customers')` registers
  the table from schema `sales` under the public entity-set name
  `sales_customers`, i.e. `GET /odata/sales_customers`. Unqualified names
  resolve in the current schema, or in the single schema that owns the table;
  if the same table name exists in several schemas, `odata_expose` raises an
  ambiguity error asking for `schema.table`.
- `CALL odata_expose_schema('sales')` exposes every base table and view of
  that schema in the current catalog (public names stay bare; schema is
  retained for resolution).
- Exposed table names are matched case-insensitively; responses echo the
  catalog's canonical casing.
- JSON follows OData v4 minimal metadata: `@odata.context`,
  `@odata.count` when `$count=true`, `value` arrays, OData error payloads
  `{"error":{"code","message"}}`.

## Known limitations

- `odata_streaming=true` (default) sends chunked JSON per DataChunk; set it to
  `false` for fully buffered responses. DuckDB's `QueryResult` itself is still
  materialized by the engine — only JSON encoding and HTTP sending are incremental.
- `odata_query_timeout_ms` interrupts local queries; remote Quack queries rely
  on the remote side's timeout.
- `odata_max_response_bytes` returns 413 for buffered responses; for streamed
  responses an over-limit document truncates the connection (status already sent).
- non-scalar columns are not exposed.
