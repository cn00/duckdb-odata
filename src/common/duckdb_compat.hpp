#pragma once

#include "duckdb.hpp"

#include <memory>
#include <string>

// DuckDB v1.5.6 predates TIMESTAMP_TZ_NS/TUPLE and has an abstract
// QueryResult, while newer versions expose a concrete QueryResult with an
// ErrorData constructor. Detect the newer API via a header introduced after
// v1.5.6; no version macro is exported to out-of-tree extensions.
#if defined(__has_include)
#if __has_include(<duckdb/common/enums/query_result_memory_type.hpp>)
#define ODATA_DUCKDB_NEW_TYPES 1
#endif
#endif

#if defined(ODATA_DUCKDB_NEW_TYPES)
namespace duckdb_odata {
inline std::unique_ptr<duckdb::QueryResult> ErrorResult(const std::string &message) {
	return duckdb::make_uniq<duckdb::QueryResult>(duckdb::ErrorData(message));
}
} // namespace duckdb_odata
#else
#include "duckdb/main/materialized_query_result.hpp"
namespace duckdb_odata {
inline std::unique_ptr<duckdb::QueryResult> ErrorResult(const std::string &message) {
	return duckdb::make_uniq<duckdb::MaterializedQueryResult>(duckdb::ErrorData(message));
}
} // namespace duckdb_odata
#endif
