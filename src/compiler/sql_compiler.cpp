#include "compiler/sql_compiler.hpp"

#include "common/string_util.hpp"
#include "compiler/expression_compiler.hpp"
#include "parser/odata_parser.hpp"

namespace duckdb_odata {

namespace {

std::string QuotedTable(const EdmEntity &entity) {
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

const EdmProperty *FindProperty(const EdmEntity &entity, const std::string &name) {
	for (auto &prop : entity.properties) {
		if (ToLower(prop.name) == ToLower(name)) {
			return &prop;
		}
	}
	return nullptr;
}

// Render a key/cursor value as a bound parameter against its column type.
std::string LiteralSql(const EdmProperty &prop, const std::string &raw_value, std::vector<duckdb::Value> &parameters) {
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
	return "CAST(? AS " + prop.duckdb_type + ")";
}

struct PlannedExpand {
	const EdmNavigationProperty *nav = nullptr;
	const EdmEntity *target = nullptr;
	std::vector<const EdmProperty *> children;
	std::string alias;
	std::string column; // collection column, or single-value prefix
	bool collection = false;
};

std::vector<PlannedExpand> PlanExpands(const ODataQuery &query, const EdmEntity &entity, const EdmModel *model) {
	std::vector<PlannedExpand> planned;
	if (query.expand.empty()) {
		return planned;
	}
	if (!model) {
		throw ODataParseException("$expand requires the exposed entity model");
	}
	for (auto &item : query.expand) {
		const EdmNavigationProperty *nav = nullptr;
		for (auto &candidate : entity.navigations) {
			if (ToLower(candidate.name) == ToLower(item.name)) {
				nav = &candidate;
				break;
			}
		}
		if (!nav) {
			throw ODataParseException("navigation property '" + item.name + "' does not exist on entity '" +
			                          entity.name + "'");
		}
		const EdmEntity *target = nullptr;
		for (auto &candidate : model->entities) {
			if (ToLower(candidate.name) == ToLower(nav->target)) {
				target = &candidate;
				break;
			}
		}
		if (!target) {
			throw ODataParseException("navigation target '" + nav->target + "' is not exposed");
		}
		if (nav->from_columns.empty() || nav->from_columns.size() != nav->to_columns.size()) {
			throw ODataParseException("navigation '" + nav->name + "' needs matching from/to column lists");
		}
		PlannedExpand plan;
		plan.nav = nav;
		plan.target = target;
		plan.collection = nav->cardinality == NavigationCardinality::ONE_TO_MANY;
		plan.alias = "__odata_nav_" + nav->name;
		plan.column = plan.alias;
		for (auto &from : nav->from_columns) {
			if (!FindProperty(entity, from)) {
				throw ODataParseException("navigation '" + nav->name + "' references unknown column '" + from + "'");
			}
		}
		for (auto &to : nav->to_columns) {
			if (!FindProperty(*target, to)) {
				throw ODataParseException("navigation '" + nav->name + "' references unknown target column '" + to +
				                          "'");
			}
		}
		if (item.select.empty()) {
			for (auto &prop : target->properties) {
				plan.children.push_back(&prop);
			}
		} else {
			for (auto &name : item.select) {
				auto prop = FindProperty(*target, name);
				if (!prop) {
					throw ODataParseException("$select property '" + name + "' does not exist on navigation '" +
					                          nav->name + "'");
				}
				plan.children.push_back(prop);
			}
		}
		for (auto &previous : planned) {
			if (ToLower(previous.nav->name) == ToLower(nav->name)) {
				throw ODataParseException("navigation property '" + nav->name + "' is expanded more than once");
			}
		}
		planned.push_back(std::move(plan));
	}
	return planned;
}

std::string ExpandJoinSql(const PlannedExpand &plan, const std::string &qualifier) {
	std::string alias = QuoteIdentifier(plan.alias);
	std::string inner = QuoteIdentifier(plan.alias + "_t");
	std::string target = QuotedTable(*plan.target);
	std::string condition;
	for (size_t i = 0; i < plan.nav->to_columns.size(); i++) {
		if (i > 0) {
			condition += " AND ";
		}
		auto target_column = plan.collection ? "k" + std::to_string(i) : plan.nav->to_columns[i];
		condition += qualifier + QuoteIdentifier(plan.nav->from_columns[i]) + " = " + alias + "." +
		             QuoteIdentifier(target_column);
	}
	if (!plan.collection) {
		return " LEFT JOIN " + target + " AS " + alias + " ON " + condition;
	}

	// One-to-many: aggregate children into one LIST<STRUCT> per parent so a
	// page never duplicates its parent rows and the JSON array is built from
	// a single (streamed) DuckDB value.
	std::string select = "SELECT ";
	std::string group_by;
	for (size_t i = 0; i < plan.nav->to_columns.size(); i++) {
		if (i > 0) {
			select += ", ";
			group_by += ", ";
		}
		select +=
		    inner + "." + QuoteIdentifier(plan.nav->to_columns[i]) + " AS " + QuoteIdentifier("k" + std::to_string(i));
		group_by += inner + "." + QuoteIdentifier(plan.nav->to_columns[i]);
	}
	select += ", list({";
	for (size_t i = 0; i < plan.children.size(); i++) {
		if (i > 0) {
			select += ", ";
		}
		select +=
		    QuoteStringLiteral(plan.children[i]->name) + ": " + inner + "." + QuoteIdentifier(plan.children[i]->name);
	}
	select += "}) AS " + QuoteIdentifier("v");
	return " LEFT JOIN (SELECT * FROM (" + select + " FROM " + target + " AS " + inner + " GROUP BY " + group_by +
	       ")) AS " + alias + " ON " + condition;
}

std::string ExpandSelectSql(const PlannedExpand &plan, JsonExpand &out) {
	out.name = plan.nav->name;
	out.collection = plan.collection;
	out.column = plan.column;
	std::string sql;
	std::string alias = QuoteIdentifier(plan.alias);
	if (plan.collection) {
		return alias + ".v AS " + QuoteIdentifier(plan.column);
	}
	for (auto *child : plan.children) {
		out.columns.push_back(child->name);
		if (!sql.empty()) {
			sql += ", ";
		}
		sql += alias + "." + QuoteIdentifier(child->name) + " AS " + QuoteIdentifier(plan.column + child->name);
	}
	return sql;
}

// Combine the user filter, authorization predicate and skiptoken range.
std::string CompileWhere(const std::string &filter, const std::string &row_filter, const std::string &cursor) {
	std::string result = filter;
	if (!row_filter.empty()) {
		result = result.empty() ? row_filter : "(" + result + ") AND (" + row_filter + ")";
	}
	if (!cursor.empty()) {
		result = result.empty() ? cursor : "(" + result + ") AND (" + cursor + ")";
	}
	return result;
}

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

struct CursorPlan {
	std::vector<const EdmProperty *> columns;
	bool descending = false;
};

CursorPlan PlanCursor(const ODataQuery &query, const EdmEntity &entity) {
	CursorPlan plan;
	std::vector<const EdmProperty *> ordered;
	bool descending = false;
	for (auto &term : query.order_by) {
		auto prop = FindProperty(entity, term.property);
		if (!prop) {
			throw ODataParseException("$orderby property '" + term.property + "' does not exist on entity '" +
			                          entity.name + "'");
		}
		if (IsComplexEdmType(prop->edm_type)) {
			throw ODataParseException("$orderby property '" + term.property + "' has a complex type");
		}
		if (!ordered.empty() && (term.order == SortOrder::DESC) != descending) {
			throw ODataParseException("$skiptoken requires all $orderby terms to share one direction");
		}
		descending = term.order == SortOrder::DESC;
		ordered.push_back(prop);
	}
	for (auto &prop : entity.properties) {
		if (!prop.is_key) {
			continue;
		}
		bool present = false;
		for (auto *existing : ordered) {
			if (ToLower(existing->name) == ToLower(prop.name)) {
				present = true;
				break;
			}
		}
		if (!present) {
			ordered.push_back(&prop);
		}
	}
	if (ordered.empty()) {
		throw ODataParseException("$skiptoken requires an entity key or $orderby");
	}
	plan.columns = std::move(ordered);
	plan.descending = descending;
	return plan;
}

std::string CompileCursorPredicate(const CursorPlan &plan, const ODataQuery &query, const std::string &qualifier,
                                   std::vector<duckdb::Value> &parameters) {
	if (query.cursor_values.empty()) {
		return "";
	}
	if (query.cursor_values.size() != plan.columns.size()) {
		throw ODataParseException("$skiptoken value count does not match the ordering key");
	}
	std::string columns;
	std::string values;
	for (size_t i = 0; i < plan.columns.size(); i++) {
		if (i > 0) {
			columns += ", ";
			values += ", ";
		}
		columns += qualifier + QuoteIdentifier(plan.columns[i]->name);
		values += LiteralSql(*plan.columns[i], query.cursor_values[i], parameters);
	}
	return "(" + columns + ") " + (plan.descending ? "< (" : "> (") + values + ")";
}

} // namespace

std::string SqlCompiler::CompileSelectList(const ODataQuery &query, const EdmEntity &entity,
                                           const std::vector<JsonExpand> &expands, const std::string &qualifier) const {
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
	for (auto *prop : selected) {
		if (!sql.empty()) {
			sql += ", ";
		}
		sql += qualifier + QuoteIdentifier(prop->name);
	}
	for (auto &expand : expands) {
		if (sql.empty()) {
			// keep a valid SELECT list even when only a navigation is selected
			sql = "1 AS __odata_expand_stub";
		}
		sql += ", " + expand.column + "__SQL"; // replaced by the caller
	}
	if (sql.empty()) {
		sql = "*";
	}
	return sql;
}

std::string SqlCompiler::CompileFilterText(const ODataQuery &query, const EdmEntity &entity,
                                           std::vector<duckdb::Value> &parameters, const std::string &qualifier) const {
	if (!query.filter) {
		return "";
	}
	ExpressionCompiler compiler(entity);
	compiler.SetParameters(parameters);
	compiler.SetQualifier(qualifier);
	return compiler.Compile(*query.filter);
}

CompiledQuery SqlCompiler::CompileCollection(const ODataQuery &query, const EdmEntity &entity, int64_t max_top,
                                             const std::string &row_filter, const EdmModel *model) const {
	CompiledQuery result;
	auto planned = PlanExpands(query, entity, model);
	std::vector<std::string> expand_selects;
	for (auto &plan : planned) {
		JsonExpand out;
		auto fragment = ExpandSelectSql(plan, out);
		if (fragment.empty()) {
			continue;
		}
		result.expands.push_back(std::move(out));
		expand_selects.push_back(std::move(fragment));
	}

	std::string qualifier = planned.empty() ? "" : QuoteIdentifier("__odata_src") + ".";
	std::string select_list = CompileSelectList(query, entity, result.expands, qualifier);
	// Replace placeholder names with the real per-expand SQL fragments.
	size_t expand_index = 0;
	for (auto &fragment : expand_selects) {
		auto placeholder = ", " + result.expands[expand_index].column + "__SQL";
		auto pos = select_list.find(placeholder);
		if (pos != std::string::npos) {
			select_list.replace(pos, placeholder.size(), ", " + fragment);
		}
		expand_index++;
	}
	std::string count_column;
	if (query.count) {
		count_column = ChooseCountColumn(query, entity);
		select_list += ", COUNT(*) OVER () AS " + QuoteIdentifier(count_column);
		result.count_column = count_column;
	}

	CursorPlan cursor;
	bool has_cursor = false;
	if (query.cursor) {
		cursor = PlanCursor(query, entity);
		has_cursor = true;
		for (size_t i = 0; i < cursor.columns.size(); i++) {
			auto name = "__odata_cursor_" + std::to_string(i);
			select_list += ", " + qualifier + QuoteIdentifier(cursor.columns[i]->name) + " AS " + QuoteIdentifier(name);
			result.cursor_columns.push_back(name);
		}
	}

	std::string sql = "SELECT " + select_list + " FROM " + QuotedTable(entity);
	if (!planned.empty()) {
		sql += " AS " + QuoteIdentifier("__odata_src");
		for (auto &plan : planned) {
			sql += ExpandJoinSql(plan, qualifier);
		}
	}

	std::string cursor_predicate =
	    has_cursor ? CompileCursorPredicate(cursor, query, qualifier, result.parameters) : "";
	std::string where =
	    CompileWhere(CompileFilterText(query, entity, result.parameters, qualifier), row_filter, cursor_predicate);
	if (!where.empty()) {
		sql += " WHERE " + where;
	}

	// $orderby: cursor queries add key columns as deterministic tie-breakers.
	std::string order;
	if (has_cursor) {
		for (size_t i = 0; i < cursor.columns.size(); i++) {
			if (i > 0) {
				order += ", ";
			}
			order += qualifier + QuoteIdentifier(cursor.columns[i]->name) + (cursor.descending ? " DESC" : " ASC");
		}
	} else if (!query.order_by.empty()) {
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
			if (IsComplexEdmType(FindProperty(entity, term.property)->edm_type)) {
				throw ODataParseException("$orderby property '" + term.property + "' has a complex type");
			}
			if (!order.empty()) {
				order += ", ";
			}
			order += qualifier + QuoteIdentifier(term.property);
			order += term.order == SortOrder::DESC ? " DESC" : " ASC";
		}
	}
	if (!order.empty()) {
		sql += " ORDER BY " + order;
	}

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
	if (!has_cursor && query.skip >= 0) {
		sql += " OFFSET " + std::to_string(query.skip);
	}

	result.sql = sql;
	return result;
}

CompiledQuery SqlCompiler::CompileCount(const ODataQuery &query, const EdmEntity &entity,
                                        const std::string &row_filter) const {
	CompiledQuery result;
	std::string sql = "SELECT COUNT(*) AS __odata_count FROM " + QuotedTable(entity);
	std::string where = CompileWhere(CompileFilterText(query, entity, result.parameters, ""), row_filter, "");
	if (!where.empty()) {
		sql += " WHERE " + where;
	}
	result.sql = sql;
	result.is_count = true;
	return result;
}

CompiledQuery SqlCompiler::CompileByKey(const ODataQuery &query, const EdmEntity &entity,
                                        const std::vector<std::string> &key_values, const std::string &row_filter,
                                        const EdmModel *model) const {
	CompiledQuery result;
	auto planned = PlanExpands(query, entity, model);
	std::vector<std::string> expand_selects;
	for (auto &plan : planned) {
		JsonExpand out;
		auto fragment = ExpandSelectSql(plan, out);
		if (fragment.empty()) {
			continue;
		}
		expand_selects.push_back(std::move(fragment));
		result.expands.push_back(std::move(out));
	}
	std::string qualifier = planned.empty() ? "" : QuoteIdentifier("__odata_src") + ".";
	std::string select_list = CompileSelectList(query, entity, result.expands, qualifier);
	size_t expand_index = 0;
	for (auto &fragment : expand_selects) {
		auto placeholder = ", " + result.expands[expand_index].column + "__SQL";
		auto pos = select_list.find(placeholder);
		if (pos != std::string::npos) {
			select_list.replace(pos, placeholder.size(), ", " + fragment);
		}
		expand_index++;
	}
	std::string sql = "SELECT " + select_list + " FROM " + QuotedTable(entity);
	if (!planned.empty()) {
		sql += " AS " + QuoteIdentifier("__odata_src");
		for (auto &plan : planned) {
			sql += ExpandJoinSql(plan, qualifier);
		}
	}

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
	std::string where;
	for (size_t i = 0; i < keys.size(); i++) {
		if (i > 0) {
			where += " AND ";
		}
		where +=
		    qualifier + QuoteIdentifier(keys[i]->name) + " = " + LiteralSql(*keys[i], key_values[i], result.parameters);
	}
	where = CompileWhere(where, row_filter, "");
	sql += " WHERE " + where + " LIMIT 1";
	result.sql = sql;
	return result;
}

} // namespace duckdb_odata
