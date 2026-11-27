//===----------------------------------------------------------------------===//
// odata / transport / local
//
// ExecutionBackend that runs compiled OData SQL on the local DuckDB instance.
//===----------------------------------------------------------------------===//
#pragma once

#include "execution/query_executor.hpp"

namespace duckdb_odata {

class LocalDuckDBExecutor : public QueryExecutor {
public:
	std::unique_ptr<duckdb::QueryResult> Execute(duckdb::Connection &con, const CompiledQuery &query) const override;
	// Runs the query locally and interrupts the connection when the deadline
	// expires. A timeout of zero disables the deadline.
	std::unique_ptr<duckdb::QueryResult> Execute(duckdb::Connection &con, const CompiledQuery &query,
	                                             int64_t timeout_ms) const;
};

} // namespace duckdb_odata
