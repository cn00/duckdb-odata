#include "compiler/sql_compiler.hpp"

#include "common/string_util.hpp"
#include "compiler/expression_compiler.hpp"
#include "parser/odata_parser.hpp"

namespace duckdb_odata {

namespace {

std::string QuotedTable(const EdmEntity &entity) {
	// Fully qualify when catalog/schema are known; otherwise let DuckDB's
	// search path resolve the (possibly schema-scoped) name.
	if (!entity.catalog.empty() && !entity.schema.empty()) {
		return QuoteIdentifier(entity.catalog) + "." + QuoteIdentifier(entity.schema) + "." +
		       QuoteIdentifier(entity.table);
	}
	if (!entity.schema.empty()) {
		return QuoteIdentifier(entity.schema) + "." + QuoteIdentifier(entity.table);
	}
	return QuoteIdentifier(entity.table);
}

bool IsStringDuckType(const std::string &type) {
	auto base = ToLower(type);
	auto paren = base.find('(');
	if (paren != std::string::npos) {
		base = base.substr(0, paren);
	}
	base = Trim(base);
	return base == "varchar" || base == "text" || base == "string" || base == "char" || base == "bpchar" ||
	       base == "uuid" || base == "blob";
}

// Render a key value as a bound parameter against the DuckDB key column type.
std::string KeyLiteralSql(const EdmProperty &prop, const std::string &raw_value,
                          std::vector<duckdb::Value> &parameters) {
	// strip surrounding quotes if the caller passed a quoted representation
	std::string value = raw_value;
	if (value.size() >= 2 && value.front() == '\'' && value.back() == '\'') {
		value = value.substr(1, value.size() - 2);
		std::string decoded;
		for (size_t i = 0; i < value.size(); i++) {
			decoded += value[i];
			if (value[i] == '\'' && i + 1 < value.size() && value[i + 1] == '\'') {
				i++;
			}
		}
		value = std::move(decoded);
	}
	parameters.emplace_back(value);
	if (prop.edm_type == EdmType::STRING || prop.edm_type == EdmType::GUID || prop.edm_type == EdmType::BINARY) {
		return "?";
	}
	// numeric/temporal key: cast the bound string to the catalog-provided type
	return "CAST(? AS " + prop.duckdb_type + ")";
}

} // namespace

std::string SqlCompiler::CompileSelectList(const ODataQuery &query, const EdmEntity &entity) const {
	// property lower -> canonical EdmProperty
	std::vector<const EdmProperty *> selected;
	if (query.select.empty()) {
		for (auto &prop : entity.properties) {
			selected.push_back(&prop);
		}
	} else {
		for (auto &name : query.select) {
			bool found = false;
			for (auto &prop : entity.properties) {
				if (ToLower(prop.name) == ToLower(name)) {
					selected.push_back(&prop);
					found = true;
					break;
				}
			}
			if (!found) {
				throw ODataParseException("$select property '" + name + "' does not exist on entity '" + entity.name +
				                          "'");
			}
		}
	}
	std::string sql;
	for (size_t i = 0; i < selected.size(); i++) {
		if (i > 0) {
			sql += ", ";
		}
		sql += QuoteIdentifier(selected[i]->name);
	}
	if (selected.empty()) {
		sql = "*";
	}
	return sql;
}

std::string SqlCompiler::CompileFilterText(const ODataQuery &query, const EdmEntity &entity,
                                           std::vector<duckdb::Value> &parameters) const {
	if (!query.filter) {
		return "";
	}
	ExpressionCompiler compiler(entity);
	compiler.SetParameters(parameters);
	return compiler.Compile(*query.filter);
}

// Combine the user filter with the authorization-derived row predicate. Both
// sides have already been validated/typed; nothing is taken from the URL here.
std::string CompileWhere(const std::string &filter, const std::string &row_filter) {
	if (filter.empty()) {
		return row_filter;
	}
	if (row_filter.empty()) {
		return filter;
	}
	return "(" + filter + ") AND (" + row_filter + ")";
}

// Pick a synthetic name that cannot collide with a real property or $select.
std::string ChooseCountColumn(const ODataQuery &query, const EdmEntity &entity) {
	for (int suffix = 0;; suffix++) {
		auto name = std::string("__odata_count") + (suffix == 0 ? "" : "_" + std::to_string(suffix));
		bool used = false;
		for (auto &prop : entity.properties) {
			if (ToLower(prop.name) == ToLower(name)) {
				used = true;
				break;
			}
		}
		for (auto &selected : query.select) {
			if (ToLower(selected) == ToLower(name)) {
				used = true;
				break;
			}
		}
		if (!used) {
			return name;
		}
	}
}

CompiledQuery SqlCompiler::CompileCollection(const ODataQuery &query, const EdmEntity &entity, int64_t max_top,
                                             const std::string &row_filter) const {
	CompiledQuery result;
	std::string select_list = CompileSelectList(query, entity);
	if (query.count) {
		result.count_column = ChooseCountColumn(query, entity);
		select_list += ", COUNT(*) OVER () AS " + QuoteIdentifier(result.count_column);
	}

	std::string sql = "SELECT " + select_list + " FROM " + QuotedTable(entity);
	std::string where = CompileWhere(CompileFilterText(query, entity, result.parameters), row_filter);
	if (!where.empty()) {
		sql += " WHERE " + where;
	}

	// $orderby
	if (!query.order_by.empty()) {
		std::string order;
		for (auto &term : query.order_by) {
			bool found = false;
			for (auto &prop : entity.properties) {
				if (ToLower(prop.name) == ToLower(term.property)) {
					found = true;
					break;
				}
			}
			if (!found) {
				throw ODataParseException("$orderby property '" + term.property + "' does not exist on entity '" +
				                          entity.name + "'");
			}
			if (!order.empty()) {
				order += ", ";
			}
			order += QuoteIdentifier(term.property);
			order += term.order == SortOrder::DESC ? " DESC" : " ASC";
		}
		sql += " ORDER BY " + order;
	}

	// $skip / $top (cap $top with server side limit)
	int64_t top = -1;
	if (query.top >= 0) {
		top = query.top;
		if (max_top >= 0 && top > max_top) {
			top = max_top;
		}
	}
	if (top >= 0) {
		sql += " LIMIT " + std::to_string(top);
	}
	if (query.skip >= 0) {
		sql += " OFFSET " + std::to_string(query.skip);
	}

	result.sql = sql;
	return result;
}

CompiledQuery SqlCompiler::CompileCount(const ODataQuery &query, const EdmEntity &entity,
                                        const std::string &row_filter) const {
	CompiledQuery result;
	std::string sql = "SELECT COUNT(*) AS __odata_count FROM " + QuotedTable(entity);
	std::string where = CompileWhere(CompileFilterText(query, entity, result.parameters), row_filter);
	if (!where.empty()) {
		sql += " WHERE " + where;
	}
	result.sql = sql;
	result.is_count = true;
	return result;
}

CompiledQuery SqlCompiler::CompileByKey(const ODataQuery &query, const EdmEntity &entity,
                                        const std::vector<std::string> &key_values,
                                        const std::string &row_filter) const {
	std::vector<const EdmProperty *> keys;
	for (auto &prop : entity.properties) {
		if (prop.is_key) {
			keys.push_back(&prop);
		}
	}
	if (keys.empty()) {
		throw ODataParseException("entity '" + entity.name + "' has no key configured");
	}
	if (key_values.size() != keys.size()) {
		throw ODataParseException("key lookup expects " + std::to_string(keys.size()) + " key value(s), got " +
		                          std::to_string(key_values.size()));
	}
	CompiledQuery result;
	std::string select_list = CompileSelectList(query, entity);
	std::string sql = "SELECT " + select_list + " FROM " + QuotedTable(entity) + " WHERE ";
	std::string where;
	for (size_t i = 0; i < keys.size(); i++) {
		if (i > 0) {
			where += " AND ";
		}
		where += QuoteIdentifier(keys[i]->name) + " = " + KeyLiteralSql(*keys[i], key_values[i], result.parameters);
	}
	sql += CompileWhere(where, row_filter);
	// OData: key lookup returns at most one entity
	sql += " LIMIT 1";
	result.sql = sql;
	return result;
}

} // namespace duckdb_odata
