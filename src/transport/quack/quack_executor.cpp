#include "transport/quack/quack_executor.hpp"

#include "common/string_util.hpp"

#include "duckdb.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/query_result.hpp"

#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>

namespace duckdb_odata {

namespace {

// Quack accepts plain SQL, not DuckDB prepared-statement handles. Values are
// typed `Value`s produced by the compiler, so ToSQLString() is safe here.
std::string RenderParameters(const std::string &sql, const std::vector<duckdb::Value> &parameters) {
	if (parameters.empty()) {
		return sql;
	}
	std::string rendered;
	size_t next = 0;
	for (char c : sql) {
		if (c == '?' && next < parameters.size()) {
			rendered += parameters[next++].ToSQLString();
		} else {
			rendered += c;
		}
	}
	return rendered;
}

} // namespace

std::string QuackExecutor::AttachableTarget(const std::string &endpoint) {
	if (endpoint.rfind("quack://", 0) == 0) {
		return "quack:" + endpoint.substr(strlen("quack://"));
	}
	return endpoint;
}

bool QuackExecutor::EnsureAttached(duckdb::Connection &con, std::string &error) const {
	auto check =
	    con.Query("SELECT count(*) FROM duckdb_databases() WHERE database_name = " + QuoteStringLiteral(alias));
	if (check->HasError()) {
		error = check->GetError();
		return false;
	}
	auto chunk = check->Fetch();
	if (chunk && chunk->size() > 0 && chunk->GetValue(0, 0).GetValue<int64_t>() > 0) {
		return true;
	}
	std::string attach = "ATTACH " + QuoteStringLiteral(AttachableTarget(endpoint)) + " AS " + QuoteIdentifier(alias);
	if (!token.empty()) {
		attach += " (TOKEN " + QuoteStringLiteral(token) + ")";
	}
	auto attached = con.Query(attach);
	if (attached->HasError()) {
		error = attached->GetError();
		return false;
	}
	return true;
}

std::unique_ptr<duckdb::QueryResult> QuackExecutor::Execute(duckdb::Connection &con, const CompiledQuery &query) const {
	std::string error;
	if (!EnsureAttached(con, error)) {
		return std::make_unique<duckdb::QueryResult>(duckdb::ErrorData("quack remote execution failed: " + error));
	}
	// Only the compiled SQL crosses the wire; OData semantics stay local.
	auto remote_sql = RenderParameters(query.sql, query.parameters);
	auto sql = "SELECT * FROM quack_query(" + QuoteStringLiteral(alias) + ", " + QuoteStringLiteral(remote_sql) + ")";
	return con.Query(sql);
}

std::unique_ptr<duckdb::QueryResult> QuackExecutor::Execute(duckdb::Connection &con, const CompiledQuery &query,
                                                            int64_t timeout_ms) const {
	if (timeout_ms <= 0) {
		return Execute(con, query);
	}
	std::mutex mutex;
	std::condition_variable completed;
	bool done = false;
	std::thread watchdog([&] {
		std::unique_lock<std::mutex> lock(mutex);
		if (!completed.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return done; })) {
			con.Interrupt();
		}
	});
	auto result = Execute(con, query);
	{
		std::lock_guard<std::mutex> lock(mutex);
		done = true;
	}
	completed.notify_one();
	watchdog.join();
	return result;
}

} // namespace duckdb_odata
