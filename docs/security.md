# duckdb-odata security model (v0.2)

Security is layered in front of the parser and compiler so that no client
input can reach SQL unvalidated (design doc §34-§40).

## Layer order

```
HTTP
 ├─ authentication   (Bearer / API Key / Basic / JWT HS256)
 ├─ authorization    (user x entity x privilege grants)
 ├─ method policy    (GET by default; writes opt-in)
 ├─ entity whitelist (expose nothing by default)
 ├─ $ query-option validation
 ├─ OData parse -> AST / write JSON validation
 ├─ semantic validation against the live catalog
 ├─ row-level policy (tenant predicate from the authenticated identity)
 └─ SQL generation (quoted identifiers / bound parameters / typed expression AST)
```

## Authentication

Optional shared-secret bearer token (design doc §35):

```sql
CALL odata_serve('http://0.0.0.0:8080', token := 'secret');
```

Leaving the token out does **not** disable auth: `odata_serve()` generates a
random 128-bit token (32 uppercase hex chars) and returns it in the
`auth_token` column of its one-row result (`listen_uri`/`listen_url`/
`auth_token`). Pass `token := ''` to run with authentication disabled — local
development only.

Requests must then send `Authorization: Bearer secret`; otherwise the server
answers `401`. The scheme match is case-insensitive and the token comparison
is constant-time. Tokens are compared in memory only; enable TLS via a reverse
proxy in front of the extension (the socket backend has no TLS).

### Pluggable schemes (v0.2)

```sql
CALL odata_serve('http://0.0.0.0:8080', auth := 'api_key', token := 'key-123');
CALL odata_serve('http://0.0.0.0:8080', auth := 'basic', token := '');
CALL odata_serve('http://0.0.0.0:8080', auth := 'jwt', token := '',
                 jwt_secret := 'shared-secret');
```

| Scheme | Client credential | Notes |
| --- | --- | --- |
| `bearer` | `Authorization: Bearer <token>` | shared secret or per-user token |
| `api_key` | `X-API-Key: <key>` (or `Authorization: ApiKey <key>`) | shared secret or per-user key |
| `basic` | `Authorization: Basic base64(user:password)` | per-user credentials |
| `jwt` | `Authorization: Bearer <jwt>` | HS256 signature, `sub`, `tenant`, `roles`, `exp` |

Per-user secrets map to an OData principal and tenant:

```sql
CALL odata_credential('alice', 'pw-a', 'tenant-A');
CALL odata_credential('bob', 'pw-b', tenant := 'tenant-B');
```

JWT validation is self-contained (SHA-256/HMAC in `src/auth/auth.cpp`): tokens
with an unknown algorithm, bad signature or expired `exp` are rejected with
`401`.

## Authorization / exposure control

The default is **expose nothing** (design doc §15):

```sql
CALL odata_expose('customers');        -- exactly one table
CALL odata_expose_schema('main');      -- whole schema, explicitly
```

Every endpoint resolves tables against this whitelist; non-exposed names get
`404`. An entity can additionally expose only named columns; the policy is
applied to metadata, `$select`, `$filter`, `$orderby` and key lookups:

```sql
CALL odata_expose('customers', columns := ['id', 'name']);
```

### User grants and tenant isolation (v0.2)

```sql
CALL odata_grant('alice', 'customers', 'SELECT');   -- also INSERT/UPDATE/DELETE, '*'
CALL odata_revoke('alice', 'customers', 'SELECT');
CALL odata_rls('orders', 'tenant_id');              -- tenant predicate on orders
```

The decision chain is `HTTP identity → entity → grant → allowed columns/rows →
SQL`. If no grants are configured at all, v0.1 behaviour is preserved (every
authenticated caller can use every exposed entity). Once at least one grant
exists, access is denied unless the user, the entity, or both are `*`. The
tenant predicate comes from `odata_credential(..., tenant)` or the JWT `tenant`
claim; a caller without a tenant gets `403` on RLS-protected entities. The
predicate is validated against the exposed entity model and combined with
`$filter` into one SQL statement, so `$count` and rows share one snapshot.

## Read-only default and opt-in writes

- By default only GET is routed. `odata_serve(..., read_only := false)` enables POST/PATCH/DELETE.
- Writes use bound parameters, public column validation and per-request transactions.
- The shared Bearer token authorizes all enabled operations on exposed entities.
- Write request bodies are limited to 1 MiB; details and remaining limits are in [writes.md](writes.md).
- A separate DuckDB `Connection` per request keeps requests isolated.

## Injection resistance

- `$select`, `$orderby` and `$filter` identifiers are looked up in the live
  catalog columns and then emitted through `QuoteIdentifier` (double-quote
  escaping).
- Literals are bound as DuckDB prepared-statement parameters (`?`), including
  string literals compared to numeric/temporal columns (typed `CAST(? AS
  <type>)`); identifiers come only from the live entity model.
- Unknown properties, functions outside the whitelist, unknown `$`-options and
  malformed filter syntax produce `400` before any SQL is built.
- No code path concatenates raw user text into a SQL string.

## Resource limits

`SET odata_*` variables (design doc §39):

| Setting | default | enforced |
| --- | --- | --- |
| `odata_max_top` | 10000 | ✅ caps `$top` |
| `odata_max_filter_depth` | 64 | parser uses recursion limits |
| `odata_max_expand_depth` | 1 | v0.3: maximum `$expand`/nested `$select` navigation depth |
| `odata_max_response_bytes` | 100 MiB | ✅ response overage → 413 |
| `odata_query_timeout_ms` | 0 | ✅ interrupts the query at deadline |
| `odata_page_size` | 0 (off) | ✅ server-driven pages and `@odata.nextLink` |
| `odata_max_concurrent_queries` | 0 (off) | ✅ excess requests → 503 |
| `odata_streaming` | true | ✅ chunked DataChunk → JSON → HTTP stream |

Reading happens once when `odata_serve` is invoked, so set the variables
before starting the server. For streamed responses, an over-limit document
truncates the connection (the HTTP status was already sent) instead of
returning a 413.

## Deployment notes

- Run DuckDB + this extension behind a TLS-terminating reverse proxy (nginx,
  Envoy, …) for anything beyond localhost (§3).
- Tenant isolation is available via `odata_rls`; it is only applied to OData
  read/write queries going through this extension, not to other DuckDB clients.
- `odata_proxy(endpoint, base_path, [local_address])` runs the same compiler and
  policies locally and sends only compiled SQL to DuckDB via Quack.
