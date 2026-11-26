```sql
-- INSTALL cache_httpfs FROM community;
LOAD cache_httpfs;

CREATE SECRET if not exists duckdb_objfs_s3 (
  TYPE S3,
  PROVIDER credential_chain,
  PROFILE use1,
  REGION 'us-east-1',
  SCOPE 's3://databricks-cn/duckdb-data'
);

INSTALL duckdb_object_storage FROM community;
LOAD duckdb_object_storage;
SET duckdb_objfs_backend = 's3';
SET duckdb_objfs_bucket = 'databricks-cn';
SET duckdb_objfs_root = 'duckdb-data';
```

```sql

ATTACH 'duckdb_objfs://analytics2.db' AS analytics2 --(READ_ONLY);
```

```sql
FROM duckdb_objfs_cache_stats();
```

```sql
show schemas;
```

```sql
use analytics.main;
show tables;
```

```sql
-- update analytics.main.my_table
-- set loaded = true;
from analytics.main.my_table;
```