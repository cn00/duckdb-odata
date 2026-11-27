//===----------------------------------------------------------------------===//
// odata / transport / quack
//
// ExecutionBackend that sends the compiler's SQL to a remote DuckDB through
// the Quack table functions. The Quack protocol is never reimplemented here.
//===----------------------------------------------------------------------===//
#pragma once

#include "execution/query_executor.hpp"

#include <string>

namespace duckdb_odata {

class QuackExecutor : public QueryExecutor {
public:
	explicit QuackExecutor(std::string endpoint, std::string alias = "__odata_quack_remote", std::string token = "")
	    : endpoint(std::move(endpoint)), alias(std::move(alias)), token(std::move(token)) {
	}

	std::unique_ptr<duckdb::QueryResult> Execute(duckdb::Connection &con, const CompiledQuery &query) const override;
	std::unique_ptr<duckdb::QueryResult> Execute(duckdb::Connection &con, const CompiledQuery &query,
	                                             int64_t timeout_ms) const;

	// Translate a quack:// URL to the ATTACH target used by the quack extension.
	static std::string AttachableTarget(const std::string &endpoint);

private:
	// Lazily ATTACH the remote database (the quack extension owns the protocol).
	bool EnsureAttached(duckdb::Connection &con, std::string &error) const;

	std::string endpoint;
	std::string alias;
	std::string token;
};

} // namespace duckdb_odata
