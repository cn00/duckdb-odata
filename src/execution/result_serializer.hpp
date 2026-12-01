//===----------------------------------------------------------------------===//
// odata / execution / result serializer
//
// Serializes a DuckDB QueryResult as an OData JSON payload (design doc
// sections 32-33). The encoder is row- and chunk-incremental so the same code
// serves buffered responses and the v0.2 DataChunk -> JSON -> HTTP stream.
//===----------------------------------------------------------------------===//
#pragma once

#include "duckdb/common/typedefs.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace duckdb {

class DataChunk;
class QueryResult;
class Value;

} // namespace duckdb

namespace duckdb_odata {

// v0.3: description of one expanded navigation property in the result.
// For MANY_TO_ONE the child columns are named `column_prefix + child name`;
// for ONE_TO_MANY the whole child collection is in the single `column`.
struct JsonExpand {
	std::string name;
	bool collection = false;
	std::string column;               // collection column, or single-value prefix
	std::vector<std::string> columns; // child property names (single-value case)
};

// Serialize a DuckDB value to a JSON fragment (e.g. "123", "\"abc\"").
// Dates/timestamps are normalized to ISO8601 with a `T` separator and zone.
std::string ValueToJson(const duckdb::Value &value);

// Serialize every row of the result as JSON objects separated by commas
// (no leading/trailing brackets). `rows_out` receives the number of rows.
// Columns named in `skip_columns` (e.g. the synthetic $count column) are
// omitted from every object.
std::string SerializeRows(duckdb::QueryResult &result, uint64_t &rows_out,
                          const std::vector<std::string> &skip_columns = {},
                          const std::vector<JsonExpand> &expands = {});

// Serialize one DataChunk's rows; used by the streaming transport.
std::string SerializeChunkRows(duckdb::DataChunk &chunk, duckdb::QueryResult &result, uint64_t &rows_out,
                               const std::vector<std::string> &skip_columns = {},
                               const std::vector<JsonExpand> &expands = {});

// Resolve a result column by name; returns result.ColumnCount() if absent.
duckdb::idx_t FindColumnIndex(duckdb::QueryResult &result, const std::string &name);

// Serialize only the first row as `"col":value, ...` (no braces). Returns
// false when the result contains no rows. Used for single-entity responses.
bool SerializeFirstRowMembers(duckdb::QueryResult &result, std::string &out,
                              const std::vector<std::string> &skip_columns = {},
                              const std::vector<JsonExpand> &expands = {});

} // namespace duckdb_odata
