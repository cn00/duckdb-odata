//===----------------------------------------------------------------------===//
// odata / compiler / sql compiler
//
// Compiles an ODataQuery (+ entity model) into a full DuckDB SQL string.
// Nothing from the URL ever reaches SQL unescaped: identifiers are validated
// against the entity model and emitted via QuoteIdentifier, literals via the
// expression compiler. (design doc sections 11, 12, 19, 20, 21)
//===----------------------------------------------------------------------===//
#pragma once

#include "execution/result_serializer.hpp"
#include "metadata/edm_model.hpp"
#include "parser/ast.hpp"

#include "duckdb/common/types/value.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace duckdb_odata {

struct CompiledQuery {
	std::string sql;
	// Non-empty when the SELECT list contains a window COUNT for $count.
	// The serializer removes this synthetic column from the JSON payload.
	std::string count_column;
	// Literal values from $filter/$key, bound as prepared-statement parameters.
	std::vector<duckdb::Value> parameters;
	// v0.3: expanded navigation properties and hidden paging cursor columns.
	std::vector<JsonExpand> expands;
	std::vector<std::string> cursor_columns;
	bool is_count = false;
};

class SqlCompiler {
public:
	// Compile a collection query (SELECT with optional WHERE/ORDER BY/LIMIT).
	// max_top: server-side cap for $top; -1 disables the cap.
	// row_filter: an authorization-derived predicate (e.g. tenant isolation);
	// it is combined with $filter and validated identifiers before emission.
	CompiledQuery CompileCollection(const ODataQuery &query, const EdmEntity &entity, int64_t max_top,
	                                const std::string &row_filter = "", const EdmModel *model = nullptr) const;
	// Compile a COUNT(*) query honoring only the filter and row policy.
	CompiledQuery CompileCount(const ODataQuery &query, const EdmEntity &entity,
	                           const std::string &row_filter = "") const;
	// Compile a single-entity lookup by key value(s).
	CompiledQuery CompileByKey(const ODataQuery &query, const EdmEntity &entity,
	                           const std::vector<std::string> &key_values, const std::string &row_filter = "",
	                           const EdmModel *model = nullptr) const;

private:
	std::string CompileSelectList(const ODataQuery &query, const EdmEntity &entity,
	                              const std::vector<JsonExpand> &expands, const std::string &qualifier) const;
	std::string CompileFilterText(const ODataQuery &query, const EdmEntity &entity,
	                              std::vector<duckdb::Value> &parameters, const std::string &qualifier) const;
};

} // namespace duckdb_odata
