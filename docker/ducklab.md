```sql
-- LOAD postgres_scanner;
ATTACH 'host=postgres port=5432 dbname=odata_demo user=postgres password=postgres'
    AS pg (TYPE POSTGRES, READ_ONLY);
show schemas;
```

```sql
-- 验证 postgres_scanner 能否访问 PostgreSQL 的 FOREIGN KEY
-- 注意：postgres_scanner 的 attached catalog 没有将 PostgreSQL FOREIGN KEY 映射进 duckdb_constraints()。
SELECT *
FROM duckdb_constraints()
WHERE schema_name = 'public';
```

```sql
-- 验证 attached PostgreSQL catalog 是否允许直接访问其系统 schema：
SELECT *
FROM pg.pg_catalog.pg_constraint
Where contype = 'f'
-- LIMIT 1;
```

```sql
SELECT
    oid,
    conname,
    conrelid,
    confrelid,
    conkey,
    confkey,
    confupdtype,
    confdeltype
FROM pg.pg_catalog.pg_constraint
WHERE contype = 'f'
ORDER BY conname;
```