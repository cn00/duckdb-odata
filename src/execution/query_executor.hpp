//===----------------------------------------------------------------------===//
// odata / execution / query executor
//
// ExecutionBackend contract (design doc section 31). Implementations live in
// src/transport/local (local DuckDB) and src/transport/quack (remote DuckDB
// via Quack). The compiler, metadata and serializer layers are shared by both.
//===----------------------------------------------------------------------===//
#pragma once

#include "compiler/sql_compiler.hpp"

#include <memory>

namespace duckdb {

class Connection;
class QueryResult;
class DatabaseInstance;

} // namespace duckdb

namespace duckdb_odata {

class QueryExecutor {
public:
	virtual ~QueryExecutor() = default;

	// Execute a compiled query against the given connection. The returned
	// QueryResult owns its data independent of further calls.
	virtual std::unique_ptr<duckdb::QueryResult> Execute(duckdb::Connection &con, const CompiledQuery &query) const = 0;
};

} // namespace duckdb_odata
