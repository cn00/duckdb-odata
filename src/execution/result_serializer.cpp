#include "execution/result_serializer.hpp"

#include "common/string_util.hpp"

#include "duckdb.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/main/query_result.hpp"

#include <algorithm>
#include <cmath>

namespace duckdb_odata {

using duckdb::Value;

namespace {

std::string FormatDouble(double d) {
	if (std::isnan(d) || std::isinf(d)) {
		return "null";
	}
	std::string s = std::to_string(d);
	// trim trailing zeros, keep at least one fraction digit
	auto dot = s.find('.');
	if (dot != std::string::npos) {
		auto end = s.size();
		while (end > dot + 1 && s[end - 1] == '0') {
			end--;
		}
		if (end == dot + 1) {
			end++; // keep ".0"
		}
		s = s.substr(0, end);
	}
	return s;
}

std::string Base64Encode(const char *data, size_t len) {
	static const char *tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	std::string out;
	out.reserve(((len + 2) / 3) * 4);
	size_t i = 0;
	while (i + 3 <= len) {
		unsigned n = (static_cast<unsigned char>(data[i]) << 16) | (static_cast<unsigned char>(data[i + 1]) << 8) |
		             static_cast<unsigned char>(data[i + 2]);
		out += tbl[(n >> 18) & 63];
		out += tbl[(n >> 12) & 63];
		out += tbl[(n >> 6) & 63];
		out += tbl[n & 63];
		i += 3;
	}
	if (i + 1 == len) {
		unsigned n = static_cast<unsigned char>(data[i]) << 16;
		out += tbl[(n >> 18) & 63];
		out += tbl[(n >> 12) & 63];
		out += "==";
	} else if (i + 2 == len) {
		unsigned n = (static_cast<unsigned char>(data[i]) << 16) | (static_cast<unsigned char>(data[i + 1]) << 8);
		out += tbl[(n >> 18) & 63];
		out += tbl[(n >> 12) & 63];
		out += tbl[(n >> 6) & 63];
		out += "=";
	}
	return out;
}

// DuckDB renders timestamps with a space ("2026-01-02 03:04:05"). OData/ISO8601
// requires a `T` separator and an explicit zone. Naive timestamps are treated
// as UTC (documented assumption); TIMESTAMP_TZ keeps its real offset.
std::string Iso8601DateTime(const std::string &raw) {
	std::string value = raw;
	auto space = value.find(' ');
	if (space != std::string::npos) {
		value[space] = 'T';
	}
	auto time_start = value.find('T');
	if (time_start == std::string::npos) {
		return value + "Z";
	}
	// Find an offset starting after the time-of-day portion. Ignore '-' that
	// belongs to a (BC) date prefix by requiring a ':' earlier in the string.
	auto offset = value.find_first_of("+-", time_start + 1);
	if (offset != std::string::npos) {
		auto tail = value.substr(offset + 1);
		if (tail.size() == 2 && std::all_of(tail.begin(), tail.end(), [](char c) { return c >= '0' && c <= '9'; })) {
			value += ":00";
		}
		return value;
	}
	return value + "Z";
}

bool IsSkipped(const std::string &column, const std::vector<std::string> &skip_columns) {
	for (auto &skipped : skip_columns) {
		if (ToLower(column) == ToLower(skipped)) {
			return true;
		}
	}
	return false;
}

bool IsExpandColumn(const std::string &column, const std::vector<JsonExpand> &expands) {
	for (auto &expand : expands) {
		if (ToLower(column) == ToLower(expand.column)) {
			return true;
		}
		if (!expand.collection && column.size() > expand.column.size() &&
		    ToLower(column.substr(0, expand.column.size())) == ToLower(expand.column)) {
			return true;
		}
	}
	return false;
}

// Append `"nav":{...}` / `"nav":[...]` members for the expanded properties of
// one row. All values come from the same DataChunk row: no extra query and no
// per-entity buffering is needed.
void AppendExpandMembers(std::string &out, duckdb::DataChunk &chunk, duckdb::QueryResult &result, duckdb::idx_t row,
                         const std::vector<JsonExpand> &expands) {
	for (auto &expand : expands) {
		out += ",\"" + JsonEscape(expand.name) + "\":";
		if (expand.collection) {
			auto index = FindColumnIndex(result, expand.column);
			if (index >= chunk.ColumnCount()) {
				out += "[]";
				continue;
			}
			auto value = chunk.GetValue(index, row);
			out += value.IsNull() ? "[]" : ValueToJson(value);
			continue;
		}
		out += "{";
		bool first = true;
		for (auto &child : expand.columns) {
			auto column = expand.column + child;
			auto index = FindColumnIndex(result, column);
			if (index >= chunk.ColumnCount()) {
				continue;
			}
			if (!first) {
				out += ",";
			}
			first = false;
			out += "\"" + JsonEscape(child) + "\":" + ValueToJson(chunk.GetValue(index, row));
		}
		out += "}";
	}
}

} // namespace

std::string ValueToJson(const Value &value) {
	if (value.IsNull()) {
		return "null";
	}
	// The DuckDB JSON extension stores JSON as VARCHAR with a "JSON" alias.
	// Its text is already valid JSON, so emit it verbatim instead of quoting.
	if (ToLower(value.type().GetAlias()) == "json") {
		return value.ToString();
	}
	switch (value.type().id()) {
	case duckdb::LogicalTypeId::BOOLEAN:
		return value.GetValue<bool>() ? "true" : "false";
	case duckdb::LogicalTypeId::TINYINT:
	case duckdb::LogicalTypeId::SMALLINT:
	case duckdb::LogicalTypeId::INTEGER:
	case duckdb::LogicalTypeId::BIGINT:
	case duckdb::LogicalTypeId::UTINYINT:
	case duckdb::LogicalTypeId::USMALLINT:
	case duckdb::LogicalTypeId::UINTEGER:
	case duckdb::LogicalTypeId::UBIGINT:
		return value.ToString();
	case duckdb::LogicalTypeId::FLOAT:
	case duckdb::LogicalTypeId::DOUBLE:
		return FormatDouble(value.GetValue<double>());
	case duckdb::LogicalTypeId::HUGEINT:
	case duckdb::LogicalTypeId::UHUGEINT:
	case duckdb::LogicalTypeId::DECIMAL:
		return value.ToString();
	case duckdb::LogicalTypeId::DATE:
	case duckdb::LogicalTypeId::TIME:
	case duckdb::LogicalTypeId::TIME_TZ:
		return "\"" + JsonEscape(value.ToString()) + "\"";
	case duckdb::LogicalTypeId::TIMESTAMP:
	case duckdb::LogicalTypeId::TIMESTAMP_SEC:
	case duckdb::LogicalTypeId::TIMESTAMP_MS:
	case duckdb::LogicalTypeId::TIMESTAMP_NS:
	case duckdb::LogicalTypeId::TIMESTAMP_TZ:
	case duckdb::LogicalTypeId::TIMESTAMP_TZ_NS:
		return "\"" + JsonEscape(Iso8601DateTime(value.ToString())) + "\"";
	case duckdb::LogicalTypeId::VARCHAR:
	case duckdb::LogicalTypeId::UUID:
		return "\"" + JsonEscape(value.ToString()) + "\"";
	case duckdb::LogicalTypeId::BLOB: {
		auto blob = value.GetValue<std::string>();
		return "\"" + Base64Encode(blob.data(), blob.size()) + "\"";
	}
	case duckdb::LogicalTypeId::LIST:
	case duckdb::LogicalTypeId::ARRAY: {
		auto &children = value.type().id() == duckdb::LogicalTypeId::LIST ? duckdb::ListValue::GetChildren(value)
		                                                                  : duckdb::ArrayValue::GetChildren(value);
		std::string out = "[";
		for (size_t i = 0; i < children.size(); i++) {
			if (i > 0) {
				out += ",";
			}
			out += ValueToJson(children[i]);
		}
		return out + "]";
	}
	case duckdb::LogicalTypeId::STRUCT:
	case duckdb::LogicalTypeId::TUPLE: {
		auto &children = duckdb::StructValue::GetChildren(value);
		std::string out = "{";
		for (size_t i = 0; i < children.size(); i++) {
			if (i > 0) {
				out += ",";
			}
			auto &name = duckdb::StructType::IsUnnamed(value.type())
			                 ? duckdb::TupleType::GetChildName(i)
			                 : static_cast<const std::string &>(duckdb::StructType::GetChildName(value.type(), i));
			out += "\"" + JsonEscape(name) + "\":" + ValueToJson(children[i]);
		}
		return out + "}";
	}
	case duckdb::LogicalTypeId::MAP: {
		// DuckDB MAP has no OData equivalent; expose it as an array of
		// {"key": ..., "value": ...} pairs (documented in odata-support.md).
		auto &children = duckdb::MapValue::GetChildren(value);
		std::string out = "[";
		for (size_t i = 0; i < children.size(); i++) {
			if (i > 0) {
				out += ",";
			}
			auto &entry = children[i];
			auto &fields = duckdb::StructValue::GetChildren(entry);
			std::string key = !fields.empty() ? ValueToJson(fields[0]) : "null";
			std::string val = fields.size() > 1 ? ValueToJson(fields[1]) : "null";
			out += "{\"key\":" + key + ",\"value\":" + val + "}";
		}
		return out + "]";
	}
	case duckdb::LogicalTypeId::UNION: {
		auto tag = duckdb::UnionValue::GetTag(value);
		auto &name = duckdb::UnionType::GetMemberName(value.type(), tag);
		std::string out = "{\"$type\":\"" + JsonEscape(static_cast<const std::string &>(name)) + "\",\"value\":";
		out += ValueToJson(duckdb::UnionValue::GetValue(value));
		return out + "}";
	}
	case duckdb::LogicalTypeId::INTERVAL:
	case duckdb::LogicalTypeId::GEOMETRY:
		return "\"" + JsonEscape(value.ToString()) + "\"";
	default:
		// fallback: string-ify so the payload stays valid JSON
		return "\"" + JsonEscape(value.ToString()) + "\"";
	}
}

duckdb::idx_t FindColumnIndex(duckdb::QueryResult &result, const std::string &name) {
	for (duckdb::idx_t c = 0; c < result.ColumnCount(); c++) {
		if (ToLower(static_cast<const std::string &>(result.ColumnName(c))) == ToLower(name)) {
			return c;
		}
	}
	return result.ColumnCount();
}

std::string SerializeChunkRows(duckdb::DataChunk &chunk, duckdb::QueryResult &result, uint64_t &rows_out,
                               const std::vector<std::string> &skip_columns, const std::vector<JsonExpand> &expands) {
	std::string body;
	auto n = chunk.size();
	for (duckdb::idx_t r = 0; r < n; r++) {
		if (rows_out > 0) {
			body += ",";
		}
		body += "{";
		bool first_column = true;
		for (duckdb::idx_t c = 0; c < chunk.ColumnCount(); c++) {
			auto &name = static_cast<const std::string &>(result.ColumnName(c));
			if (IsSkipped(name, skip_columns) || IsExpandColumn(name, expands)) {
				continue;
			}
			if (!first_column) {
				body += ",";
			}
			first_column = false;
			body += "\"" + JsonEscape(name) + "\":";
			body += ValueToJson(chunk.GetValue(c, r));
		}
		if (!expands.empty()) {
			AppendExpandMembers(body, chunk, result, r, expands);
		}
		body += "}";
		rows_out++;
	}
	return body;
}

std::string SerializeRows(duckdb::QueryResult &result, uint64_t &rows_out, const std::vector<std::string> &skip_columns,
                          const std::vector<JsonExpand> &expands) {
	std::string body;
	rows_out = 0;
	while (true) {
		auto chunk = result.Fetch();
		if (!chunk) {
			break;
		}
		body += SerializeChunkRows(*chunk, result, rows_out, skip_columns, expands);
	}
	return body;
}

bool SerializeFirstRowMembers(duckdb::QueryResult &result, std::string &out,
                              const std::vector<std::string> &skip_columns, const std::vector<JsonExpand> &expands) {
	auto chunk = result.Fetch();
	if (!chunk || chunk->size() == 0) {
		return false;
	}
	duckdb::idx_t r = 0;
	bool first = true;
	for (duckdb::idx_t c = 0; c < chunk->ColumnCount(); c++) {
		auto &name = static_cast<const std::string &>(result.ColumnName(c));
		if (IsSkipped(name, skip_columns) || IsExpandColumn(name, expands)) {
			continue;
		}
		if (!first) {
			out += ",";
		}
		first = false;
		out += "\"" + JsonEscape(name) + "\":";
		out += ValueToJson(chunk->GetValue(c, r));
	}
	if (!expands.empty()) {
		std::string nested;
		AppendExpandMembers(nested, *chunk, result, r, expands);
		if (!out.empty() && !nested.empty()) {
			out += ",";
		}
		out += nested.substr(nested.empty() ? 0 : 1); // drop the leading comma
	}
	return true;
}

} // namespace duckdb_odata
