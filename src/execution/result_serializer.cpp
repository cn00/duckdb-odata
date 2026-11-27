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

} // namespace

std::string ValueToJson(const Value &value) {
	if (value.IsNull()) {
		return "null";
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
                               const std::vector<std::string> &skip_columns) {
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
			if (IsSkipped(name, skip_columns)) {
				continue;
			}
			if (!first_column) {
				body += ",";
			}
			first_column = false;
			body += "\"" + JsonEscape(name) + "\":";
			body += ValueToJson(chunk.GetValue(c, r));
		}
		body += "}";
		rows_out++;
	}
	return body;
}

std::string SerializeRows(duckdb::QueryResult &result, uint64_t &rows_out,
                          const std::vector<std::string> &skip_columns) {
	std::string body;
	rows_out = 0;
	while (true) {
		auto chunk = result.Fetch();
		if (!chunk) {
			break;
		}
		body += SerializeChunkRows(*chunk, result, rows_out, skip_columns);
	}
	return body;
}

bool SerializeFirstRowMembers(duckdb::QueryResult &result, std::string &out,
                              const std::vector<std::string> &skip_columns) {
	auto chunk = result.Fetch();
	if (!chunk || chunk->size() == 0) {
		return false;
	}
	duckdb::idx_t r = 0;
	bool first = true;
	for (duckdb::idx_t c = 0; c < chunk->ColumnCount(); c++) {
		auto &name = static_cast<const std::string &>(result.ColumnName(c));
		if (IsSkipped(name, skip_columns)) {
			continue;
		}
		if (!first) {
			out += ",";
		}
		first = false;
		out += "\"" + JsonEscape(name) + "\":";
		out += ValueToJson(chunk->GetValue(c, r));
	}
	return true;
}

} // namespace duckdb_odata
