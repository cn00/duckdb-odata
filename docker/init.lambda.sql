
-- set extension_directories = '/opt/duckdb/extensions';
LOAD '/opt/duckdb/extensions/aws.duckdb_extension';
LOAD '/opt/duckdb/extensions/httpfs.duckdb_extension';

LOAD '/opt/duckdb/extensions/cache_httpfs.duckdb_extension';
LOAD '/opt/duckdb/extensions/duckdb_object_storage.duckdb_extension';


CREATE SECRET IF NOT EXISTS duckdb_objfs_s3 (
  TYPE S3,
  PROVIDER credential_chain,
  REGION 'us-east-1',
  SCOPE 's3://databricks-cn/duckdb-data'
);
SET duckdb_objfs_backend = 's3';
SET duckdb_objfs_bucket = 'databricks-cn';
SET duckdb_objfs_root = 'duckdb-data';
SET duckdb_objfs_memory_cache_size = 268435456;
SET duckdb_objfs_metadata_cache_size = 67108864;

FROM duckdb_extensions() WHERE loaded = true;

select 'before attach';
ATTACH 'duckdb_objfs://analytics_lmd.db' AS analytics;

CREATE TABLE IF NOT EXISTS analytics.main.duckdb_settings
    FROM duckdb_settings();
CREATE TABLE IF NOT EXISTS analytics.main.duckdb_extensions
    FROM duckdb_extensions();
CALL odata_expose_schema('analytics.main');

-- -- s3 view
-- -- CREATE SECRET cfg (TYPE S3, PROVIDER credential_chain, CHAIN 'config', PROFILE 'use1');
-- CREATE SCHEMA IF NOT EXISTS s3;
-- CREATE SECRET cfg (TYPE S3, PROVIDER credential_chain);
-- CREATE OR REPLACE VIEW s3.duckdb_extensions AS
--     SELECT * FROM read_csv_auto('s3://dark-master-data/duckdb_extensions.csv');
-- CALL odata_expose_schema('s3');

-- create schema if not exists sys;
-- CREATE TABLE IF NOT EXISTS sys.duckdb_settings
--     FROM duckdb_settings();
-- CREATE TABLE IF NOT EXISTS sys.duckdb_extensions
--     FROM duckdb_extensions();
-- CALL odata_expose('sys.duckdb_settings');
-- CALL odata_expose('sys.duckdb_extensions');
-- CALL odata_expose_schema('sys');
