#include "odata_extension.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/function/function_set.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

#include "common/string_util.hpp"
#include "auth/auth.hpp"
#include "compiler/sql_compiler.hpp"
#include "metadata/metadata_generator.hpp"
#include "parser/odata_parser.hpp"
#include "server/odata_server.hpp"

#include <initializer_list>
#include <mutex>
#include <utility>

namespace duckdb {

using duckdb_odata::EntityBinding;
using duckdb_odata::ODataServerRegistry;
using duckdb_odata::ODataServerState;

namespace {

#if __has_include("duckdb/common/typed_index.hpp")
using ODataColumnName = Identifier;
#else
using ODataColumnName = string;
#endif

void AddNamedParameters(TableFunction &function,
                        std::initializer_list<std::pair<const char *, LogicalType>> parameters) {
#if __has_include("duckdb/common/typed_index.hpp")
	function.GetSignature().WithTypedKwargs("options", [&](TypedKwargs &options) {
		for (auto &parameter : parameters) {
			options.Add(parameter.first, parameter.second);
		}
	});
#else
	for (auto &parameter : parameters) {
		function.named_parameters[parameter.first] = parameter.second;
	}
#endif
}

void SetOutputCardinality(DataChunk &output, idx_t count) {
#if __has_include("duckdb/common/typed_index.hpp")
	output.SetChildCardinality(count);
#else
	output.SetCardinality(count);
#endif
}

duckdb_odata::EdmEntity ParserCompilerTestEntity() {
	duckdb_odata::EdmEntity entity;
	entity.name = "items";
	entity.catalog = "memory";
	entity.schema = "main";
	entity.table = "items";
	entity.has_key = true;
	duckdb_odata::EdmProperty id;
	id.name = "id";
	id.edm_type = duckdb_odata::EdmType::INT64;
	id.nullable = false;
	id.is_key = true;
	id.duckdb_type = "BIGINT";
	entity.properties.push_back(id);
	duckdb_odata::EdmProperty name;
	name.name = "name";
	name.duckdb_type = "VARCHAR";
	entity.properties.push_back(name);
	duckdb_odata::EdmProperty active;
	active.name = "active";
	active.edm_type = duckdb_odata::EdmType::BOOLEAN;
	active.duckdb_type = "BOOLEAN";
	entity.properties.push_back(active);
	duckdb_odata::EdmProperty amount;
	amount.name = "amount";
	amount.edm_type = duckdb_odata::EdmType::DECIMAL;
	amount.duckdb_type = "DECIMAL(18,2)";
	entity.properties.push_back(amount);
	return entity;
}

// Internal test seam: SQLLogicTests exercise parsing and SQL compilation without
// starting an HTTP server or querying a catalog.
void InternalCompileFilter(DataChunk &args, ExpressionState &, Vector &result) {
	auto entity = ParserCompilerTestEntity();
#if __has_include("duckdb/common/typed_index.hpp")
	UnaryExecutor::Execute<string_t, string_t>(args.data[0], result, [&](string_t filter) {
#else
	UnaryExecutor::Execute<string_t, string_t>(args.data[0], result, args.size(), [&](string_t filter) {
#endif
		duckdb_odata::ODataQuery query;
		auto text = std::string(filter.GetData(), filter.GetSize());
		if (!text.empty()) {
			query.filter = duckdb_odata::ParseFilter(text);
		}
		return StringVector::AddString(result, duckdb_odata::SqlCompiler().CompileCollection(query, entity, 100).sql);
	});
}

enum class ODataActionKind { STOP, ENTITY };

struct ODataActionData : public TableFunctionData {
	ODataActionKind kind;
	std::string arg;                 // table / schema
	std::string key;                 // odata_entity key column
	std::vector<std::string> keys;   // v0.3 composite key columns
	shared_ptr<DatabaseInstance> db; // strong ref keeps instance alive
	int64_t max_top = 10000;
};

struct ODataGlobalState : public GlobalTableFunctionState {
	ODataGlobalState() : done(false) {
	}
	bool done;
};

// ---- odata_serve(): quack-style one-row result ---------------------------

struct ODataServeData : public TableFunctionData {
	// call inputs (all optional, defaults mirror quack_serve)
	std::string address; // empty => localhost on a free port
	std::string token;   // honored only when token_provided
	bool token_provided = false;
	bool read_only = true;
	std::string base_path; // empty => "/odata"
	int64_t max_top = 10000;
	int64_t max_filter_depth = 64;
	int64_t max_expand_depth = 1;
	int64_t max_response_bytes = 104857600;
	int64_t query_timeout_ms = 0;
	int64_t page_size = 0;
	int64_t max_concurrent_queries = 0;
	bool streaming = true;
	std::string database; // optional catalog selected for each request
	std::string auth_scheme = "bearer";
	std::string jwt_secret;
	bool proxy = false;
	std::string remote_endpoint;
	std::string remote_token;
	shared_ptr<DatabaseInstance> db; // keeps the instance alive while serving
};

unique_ptr<FunctionData> ServeBind(ClientContext &context, TableFunctionBindInput &input,
                                   vector<LogicalType> &return_types, vector<ODataColumnName> &names) {
	auto result = make_uniq<ODataServeData>();
	result->db = context.db;
	auto mode = input.named_parameters.find("read_only");
	if (mode != input.named_parameters.end()) {
		if (mode->second.IsNull()) {
			throw InvalidInputException("read_only cannot be NULL");
		}
		result->read_only = mode->second.GetValue<bool>();
	}
	if (!input.inputs.empty()) {
		result->address = input.inputs[0].ToString();
	}
	auto it = input.named_parameters.find("token");
	if (it != input.named_parameters.end()) {
		result->token = it->second.ToString();
		result->token_provided = true;
	}
	it = input.named_parameters.find("base_path");
	if (it != input.named_parameters.end()) {
		result->base_path = it->second.ToString();
	}
	it = input.named_parameters.find("database");
	if (it != input.named_parameters.end() && !it->second.IsNull()) {
		result->database = it->second.ToString();
	}
	it = input.named_parameters.find("auth");
	if (it != input.named_parameters.end() && !it->second.IsNull()) {
		result->auth_scheme = it->second.ToString();
	}
	it = input.named_parameters.find("jwt_secret");
	if (it != input.named_parameters.end() && !it->second.IsNull()) {
		result->jwt_secret = it->second.ToString();
	}
	it = input.named_parameters.find("streaming");
	if (it != input.named_parameters.end() && !it->second.IsNull()) {
		result->streaming = it->second.GetValue<bool>();
	}
	auto read_limit = [&context](const char *name, int64_t &out) {
		Value value;
		if (context.TryGetCurrentSetting(name, value) && !value.IsNull()) {
			out = value.GetValue<int64_t>();
		}
	};
	read_limit("odata_max_top", result->max_top);
	read_limit("odata_max_filter_depth", result->max_filter_depth);
	read_limit("odata_max_expand_depth", result->max_expand_depth);
	read_limit("odata_max_response_bytes", result->max_response_bytes);
	read_limit("odata_query_timeout_ms", result->query_timeout_ms);
	read_limit("odata_page_size", result->page_size);
	read_limit("odata_max_concurrent_queries", result->max_concurrent_queries);
	Value streaming;
	if (context.TryGetCurrentSetting("odata_streaming", streaming) && !streaming.IsNull()) {
		result->streaming = streaming.GetValue<bool>();
	}
	// quack_serve-style output: one row reporting the effective endpoint
	return_types.push_back(LogicalType::VARCHAR);
	names.emplace_back("listen_uri");
	return_types.push_back(LogicalType::VARCHAR);
	names.emplace_back("listen_url");
	return_types.push_back(LogicalType::VARCHAR);
	names.emplace_back("auth_token");
	return std::move(result);
}

duckdb_odata::ODataServeConfig BuildServeConfig(const ODataServeData &serve, const std::string &token) {
	duckdb_odata::ODataServeConfig config;
	config.address = serve.address;
	config.token = token;
	config.base_path = serve.base_path;
	config.max_top = serve.max_top;
	config.max_filter_depth = serve.max_filter_depth;
	config.max_expand_depth = serve.max_expand_depth;
	config.max_response_bytes = serve.max_response_bytes;
	config.query_timeout_ms = serve.query_timeout_ms;
	config.page_size = serve.page_size;
	config.max_concurrent_queries = serve.max_concurrent_queries;
	config.read_only = serve.read_only;
	config.streaming = serve.streaming;
	config.database = serve.database;
	config.auth_scheme = serve.auth_scheme;
	config.jwt_secret = serve.jwt_secret;
	if (serve.proxy) {
		config.remote.enabled = true;
		config.remote.endpoint = serve.remote_endpoint;
		config.remote.base_path = serve.base_path;
		config.remote.token = serve.remote_token;
	}
	return config;
}

void ReportServerStart(DataChunk &output, const std::shared_ptr<duckdb_odata::ODataServerState> &state) {
	SetOutputCardinality(output, 1);
	output.data[0].SetValue(0, Value(state->listen_uri));
	output.data[1].SetValue(0, Value(state->listen_url));
	output.data[2].SetValue(0, Value(state->auth.token));
}

void ServeExecute(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &global = data_p.global_state->Cast<ODataGlobalState>();
	if (global.done) {
		return;
	}
	global.done = true;

	auto &serve = data_p.bind_data->Cast<ODataServeData>();
	// odata_serve() with no explicit token starts an authenticated server and
	// reports the auto-generated token back to the caller.
	std::string token = serve.token;
	if (!serve.token_provided) {
		token = duckdb_odata::GenerateAuthToken();
	}
	auto state = duckdb_odata::ODataServerRegistry::Get().GetOrCreate(*serve.db);
	std::string error;
	if (!duckdb_odata::StartODataServer(*state, BuildServeConfig(serve, token), error)) {
		throw InvalidInputException("odata_serve failed: %s", error);
	}
	ReportServerStart(output, state);
}

// odata_proxy(remote_endpoint, base_path): Gateway deployment. Clients still
// speak OData locally; the compiled SQL is executed by Quack on a remote
// DuckDB through the same QueryExecutor interface.
unique_ptr<FunctionData> ProxyBind(ClientContext &context, TableFunctionBindInput &input,
                                   vector<LogicalType> &return_types, vector<ODataColumnName> &names) {
	auto data = ServeBind(context, input, return_types, names);
	auto &serve = data->Cast<ODataServeData>();
	serve.proxy = true;
	serve.remote_endpoint = input.inputs.empty() ? "" : input.inputs[0].ToString();
	if (input.inputs.size() > 1) {
		serve.base_path = input.inputs[1].ToString();
	}
	// By default the gateway listens locally on a free port; an optional third
	// positional argument pins the local address (useful for deployments/tests).
	serve.address = input.inputs.size() > 2 ? input.inputs[2].ToString() : "";
	auto it = input.named_parameters.find("remote_token");
	if (it != input.named_parameters.end() && !it->second.IsNull()) {
		serve.remote_token = it->second.ToString();
	}
	return data;
}

void ProxyExecute(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &global = data_p.global_state->Cast<ODataGlobalState>();
	if (global.done) {
		return;
	}
	global.done = true;
	auto &serve = data_p.bind_data->Cast<ODataServeData>();
	if (serve.remote_endpoint.empty()) {
		throw InvalidInputException("odata_proxy requires a quack:// endpoint");
	}
	std::string token = serve.token;
	if (!serve.token_provided) {
		token = duckdb_odata::GenerateAuthToken();
	}
	auto state = duckdb_odata::ODataServerRegistry::Get().GetOrCreate(*serve.db);
	std::string error;
	if (!duckdb_odata::StartODataServer(*state, BuildServeConfig(serve, token), error)) {
		throw InvalidInputException("odata_proxy failed: %s", error);
	}
	ReportServerStart(output, state);
}

unique_ptr<FunctionData> CommonBind(ClientContext &context, ODataActionKind kind, TableFunctionBindInput &input,
                                    vector<LogicalType> &return_types, vector<ODataColumnName> &names) {
	auto result = make_uniq<ODataActionData>();
	result->kind = kind;
	result->db = context.db;
	// read v0.1 server-side limit snapshot (SET odata_max_top = ...; CALL ...)
	Value max_top_val;
	if (context.TryGetCurrentSetting("odata_max_top", max_top_val) && !max_top_val.IsNull()) {
		result->max_top = max_top_val.GetValue<int64_t>();
	}
	// "Success" output column keeps CALL valid even though no rows are returned
	return_types.push_back(LogicalType::BOOLEAN);
	names.emplace_back("Success");
	return std::move(result);
}

unique_ptr<FunctionData> StopBind(ClientContext &context, TableFunctionBindInput &input,
                                  vector<LogicalType> &return_types, vector<ODataColumnName> &names) {
	return CommonBind(context, ODataActionKind::STOP, input, return_types, names);
}

// odata_expose / odata_expose_schema: whitelist one table or every table and
// view in one schema, then report one row per exposed entity with the public
// entity-set name and the DuckDB object reference.
struct ODataExposeData : public TableFunctionData {
	std::string arg; // odata_expose: "t" / "s.t" / "db.s.t";
	                 // odata_expose_schema: "s" / "db.s"
	shared_ptr<DatabaseInstance> db;
	std::vector<std::string> columns;
};

// Single-scalar SELECT helper (current_schema()/current_catalog()); used only
// to decide how to render a table reference / entity name.
static std::string ScalarQueryResult(duckdb::Connection &con, const std::string &sql) {
	auto res = con.Query(sql);
	if (!res || res->HasError()) {
		return "";
	}
	auto chunk = res->Fetch();
	if (!chunk || chunk->size() == 0) {
		return "";
	}
	return chunk->GetValue(0, 0).ToString();
}

// Render the DuckDB table a binding points at: the bare table name when it
// lives in the current catalog + schema, "schema.table" for a non-current
// schema, "catalog.schema.table" for a non-current catalog (attached DB).
static std::string BindingTableRef(const EntityBinding &binding, const std::string &current_schema,
                                   const std::string &current_catalog) {
	if (!binding.catalog.empty() && binding.catalog != current_catalog) {
		return binding.catalog + "." + binding.schema + "." + binding.table;
	}
	if (!binding.schema.empty() && binding.schema != current_schema) {
		return binding.schema + "." + binding.table;
	}
	return binding.table;
}

// Relative public entity-set name for odata_expose_schema: a table in the
// current catalog+schema keeps the bare table name; any qualifier outside the
// current scope is prefixed with '_' separators. A non-current catalog
// always carries its schema too (e.g. 'db2.main' -> "db2_main_<table>"), so
// names stay unique across attached databases.
static std::string SchemaEntityName(const EntityBinding &binding, const std::string &current_schema,
                                    const std::string &current_catalog) {
	bool catalog_differs = !binding.catalog.empty() && binding.catalog != current_catalog;
	if (!catalog_differs && binding.schema == current_schema) {
		return binding.table;
	}
	std::string name;
	if (catalog_differs) {
		name = binding.catalog + "_";
	}
	name += binding.schema + "_" + binding.table;
	return name;
}

unique_ptr<FunctionData> ExposeBind(ClientContext &context, TableFunctionBindInput &input,
                                    vector<LogicalType> &return_types, vector<ODataColumnName> &names) {
	auto result = make_uniq<ODataExposeData>();
	result->db = context.db;
	if (!input.inputs.empty()) {
		result->arg = input.inputs[0].ToString();
	}
	auto columns = input.named_parameters.find("columns");
	if (columns != input.named_parameters.end()) {
		for (auto &value : duckdb::ListValue::GetChildren(columns->second)) {
			result->columns.push_back(value.ToString());
		}
	}
	// shared shape for odata_expose and odata_expose_schema
	return_types.push_back(LogicalType::VARCHAR);
	names.emplace_back("entity");
	return_types.push_back(LogicalType::VARCHAR);
	names.emplace_back("table");
	return std::move(result);
}

void ExposeExecute(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &global = data_p.global_state->Cast<ODataGlobalState>();
	if (global.done) {
		return;
	}
	global.done = true;

	auto &d = data_p.bind_data->Cast<ODataExposeData>();
	if (d.arg.empty()) {
		throw InvalidInputException("odata_expose requires a table name");
	}
	duckdb::Connection con(*d.db);
	EntityBinding binding;
	try {
		binding = duckdb_odata::ParseQualifiedBinding(d.arg);
		duckdb_odata::ResolveBindingTable(con, binding);
		binding.configured_columns = d.columns;
		if (!binding.configured_columns.empty()) {
			auto entity = duckdb_odata::MetadataGenerator(con).BuildEntity(binding);
			for (auto &column : binding.configured_columns) {
				bool exists = false;
				for (auto &property : entity.properties) {
					if (StringUtil::Lower(property.name) == StringUtil::Lower(column)) {
						exists = true;
						break;
					}
				}
				if (!exists) {
					throw duckdb_odata::ODataParseException("column '" + column + "' does not exist on table '" +
					                                        binding.table + "'");
				}
			}
		}
	} catch (const duckdb_odata::ODataParseException &e) {
		throw InvalidInputException("odata_expose failed: %s", e.what());
	}
	// replace an existing binding of the same entity name, else append
	{
		auto state = duckdb_odata::ODataServerRegistry::Get().GetOrCreate(*d.db);
		std::lock_guard<std::mutex> lock(state->mu);
		bool replaced = false;
		for (auto &b : state->bindings) {
			if (StringUtil::Lower(b.name) == StringUtil::Lower(binding.name)) {
				auto navigations = b.navigations;
				b = binding;
				b.navigations = std::move(navigations);
				replaced = true;
				break;
			}
		}
		if (!replaced) {
			state->bindings.push_back(binding);
		}
	}
	std::string current_schema = ScalarQueryResult(con, "SELECT current_schema()");
	std::string current_catalog = ScalarQueryResult(con, "SELECT current_catalog()");
	SetOutputCardinality(output, 1);
	output.data[0].SetValue(0, Value(binding.name));
	output.data[1].SetValue(0, Value(BindingTableRef(binding, current_schema, current_catalog)));
}

void ExposeSchemaExecute(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &global = data_p.global_state->Cast<ODataGlobalState>();
	if (global.done) {
		return;
	}
	global.done = true;

	auto &d = data_p.bind_data->Cast<ODataExposeData>();
	if (d.arg.empty()) {
		throw InvalidInputException("odata_expose_schema requires a schema name");
	}
	// arg: "schema" (current catalog) or "catalog.schema" (attached database)
	std::string catalog_arg;
	std::string schema;
	try {
		duckdb_odata::ParseQualifiedSchema(d.arg, catalog_arg, schema);
	} catch (const duckdb_odata::ODataParseException &e) {
		throw InvalidInputException("odata_expose_schema failed: %s", e.what());
	}
	auto state = duckdb_odata::ODataServerRegistry::Get().GetOrCreate(*d.db);
	duckdb::Connection con(*d.db);
	std::string catalog_scope =
	    catalog_arg.empty() ? "current_catalog()" : duckdb_odata::QuoteStringLiteral(catalog_arg);
	auto object_filter = " WHERE schema_name = " + duckdb_odata::QuoteStringLiteral(schema) +
	                     " AND NOT internal AND NOT temporary AND database_name = " + catalog_scope;
	auto res =
	    con.Query("SELECT table_name AS object_name, database_name FROM duckdb_tables()" + object_filter +
	              " UNION ALL SELECT view_name AS object_name, database_name FROM duckdb_views()" + object_filter);
	if (res->HasError()) {
		throw InvalidInputException("odata_expose_schema failed: %s", res->GetError());
	}
	std::string current_schema = ScalarQueryResult(con, "SELECT current_schema()");
	std::string current_catalog = ScalarQueryResult(con, "SELECT current_catalog()");
	std::vector<std::pair<std::string, std::string>> exposed; // (entity, table)
	auto rows = res->Collection().GetRows();
	for (idx_t r = 0; r < rows.size(); r++) {
		std::string tname = rows.GetValue(0, r).ToString();
		if (tname.empty()) {
			continue;
		}
		EntityBinding binding;
		binding.table = tname;
		binding.schema = schema;
		binding.catalog = rows.GetValue(1, r).ToString();
		// Relative naming: bare table name in the current scope, qualifier
		// prefixes outside of it (see SchemaEntityName).
		binding.name = SchemaEntityName(binding, current_schema, current_catalog);
		{
			std::lock_guard<std::mutex> lock(state->mu);
			bool found = false;
			for (auto &b : state->bindings) {
				if (StringUtil::Lower(b.name) == StringUtil::Lower(binding.name) &&
				    StringUtil::Lower(b.schema) == StringUtil::Lower(binding.schema) &&
				    StringUtil::Lower(b.catalog) == StringUtil::Lower(binding.catalog)) {
					b = binding;
					found = true;
					break;
				}
			}
			if (!found) {
				state->bindings.push_back(binding);
			}
		}
		exposed.emplace_back(binding.name, BindingTableRef(binding, current_schema, current_catalog));
	}
	SetOutputCardinality(output, exposed.size());
	for (idx_t i = 0; i < exposed.size(); i++) {
		output.data[0].SetValue(i, Value(exposed[i].first));
		output.data[1].SetValue(i, Value(exposed[i].second));
	}
}

// v0.3: odata_navigation(source, name, target, from := [...], to := [...],
// cardinality := 'many-to-one'|'one-to-many').
struct ODataNavigationData : public TableFunctionData {
	std::string source;
	std::string name;
	std::string target;
	std::vector<std::string> from;
	std::vector<std::string> to;
	std::string cardinality = "many-to-one";
	shared_ptr<DatabaseInstance> db;
};

unique_ptr<FunctionData> NavigationBind(ClientContext &context, TableFunctionBindInput &input,
                                        vector<LogicalType> &return_types, vector<ODataColumnName> &names) {
	auto result = make_uniq<ODataNavigationData>();
	result->db = context.db;
	if (input.inputs.size() < 3) {
		throw InvalidInputException("odata_navigation requires source, name and target");
	}
	result->source = input.inputs[0].ToString();
	result->name = input.inputs[1].ToString();
	result->target = input.inputs[2].ToString();
	auto read_list = [&](const char *key, std::vector<std::string> &out) {
		auto it = input.named_parameters.find(key);
		if (it == input.named_parameters.end() || it->second.IsNull()) {
			return;
		}
		for (auto &value : duckdb::ListValue::GetChildren(it->second)) {
			out.push_back(value.ToString());
		}
	};
	read_list("source_columns", result->from);
	read_list("target_columns", result->to);
	auto it = input.named_parameters.find("cardinality");
	if (it != input.named_parameters.end() && !it->second.IsNull()) {
		result->cardinality = it->second.ToString();
	}
	return_types.push_back(LogicalType::VARCHAR);
	names.emplace_back("Success");
	return std::move(result);
}

std::shared_ptr<ODataServerState> GetStateFor(ClientContext &context);

void NavigationExecute(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &global = data_p.global_state->Cast<ODataGlobalState>();
	if (global.done) {
		return;
	}
	global.done = true;
	auto &d = data_p.bind_data->Cast<ODataNavigationData>();
	if (d.name.empty() || d.from.empty() || d.from.size() != d.to.size()) {
		throw InvalidInputException("odata_navigation needs a name and matching from/to column lists");
	}
	duckdb_odata::EdmNavigationProperty nav;
	nav.name = d.name;
	nav.target = d.target;
	nav.from_columns = d.from;
	nav.to_columns = d.to;
	try {
		nav.cardinality = duckdb_odata::ParseNavigationCardinality(d.cardinality);
	} catch (const duckdb_odata::ODataParseException &e) {
		throw InvalidInputException("odata_navigation failed: %s", e.what());
	}
	auto state = GetStateFor(context);
	std::lock_guard<std::mutex> lock(state->mu);
	duckdb_odata::EntityBinding *source = nullptr;
	bool target_found = false;
	for (auto &b : state->bindings) {
		if (StringUtil::Lower(b.name) == StringUtil::Lower(d.source)) {
			source = &b;
		}
		if (StringUtil::Lower(b.name) == StringUtil::Lower(d.target)) {
			target_found = true;
		}
	}
	if (!source || !target_found) {
		throw InvalidInputException("odata_navigation failed: source and target entity sets must be exposed");
	}
	bool replaced = false;
	for (auto &existing : source->navigations) {
		if (StringUtil::Lower(existing.name) == StringUtil::Lower(nav.name)) {
			existing = nav;
			replaced = true;
			break;
		}
	}
	if (!replaced) {
		source->navigations.push_back(std::move(nav));
	}
	SetOutputCardinality(output, 1);
	output.data[0].SetValue(0, Value("Navigation registered"));
}

unique_ptr<FunctionData> EntityBind(ClientContext &context, TableFunctionBindInput &input,
                                    vector<LogicalType> &return_types, vector<ODataColumnName> &names) {
	auto data = CommonBind(context, ODataActionKind::ENTITY, input, return_types, names);
	auto &d = data->Cast<ODataActionData>();
	if (!input.inputs.empty()) {
		d.arg = input.inputs[0].ToString();
	}
	auto it = input.named_parameters.find("key");
	if (it != input.named_parameters.end()) {
		d.key = it->second.ToString();
	}
	it = input.named_parameters.find("keys");
	if (it != input.named_parameters.end() && !it->second.IsNull()) {
		for (auto &value : duckdb::ListValue::GetChildren(it->second)) {
			d.keys.push_back(value.ToString());
		}
	}
	return data;
}

unique_ptr<GlobalTableFunctionState> CommonInit(ClientContext &context, TableFunctionInitInput &input) {
	return make_uniq<ODataGlobalState>();
}

// Register / replace an exposed entity on the state of `db`.
std::shared_ptr<ODataServerState> GetStateFor(ClientContext &context) {
	return ODataServerRegistry::Get().GetOrCreate(*context.db);
}

void ActionExecute(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &global = data_p.global_state->Cast<ODataGlobalState>();
	if (global.done) {
		return; // no output rows after the first call
	}
	global.done = true;

	auto &action = data_p.bind_data->Cast<ODataActionData>();
	switch (action.kind) {
	case ODataActionKind::STOP: {
		auto state = ODataServerRegistry::Get().Find(*context.db);
		if (state) {
			StopODataServer(*state);
		}
		break;
	}
	case ODataActionKind::ENTITY: {
		if (action.arg.empty() || (action.key.empty() && action.keys.empty())) {
			throw InvalidInputException("odata_entity requires a table name and a key column");
		}
		EntityBinding binding;
		try {
			binding = duckdb_odata::ParseQualifiedBinding(action.arg);
			duckdb::Connection con(*action.db);
			duckdb_odata::ResolveBindingTable(con, binding);
		} catch (const duckdb_odata::ODataParseException &e) {
			throw InvalidInputException("odata_entity failed: %s", e.what());
		}
		if (!action.keys.empty()) {
			binding.configured_keys = action.keys;
		} else {
			binding.configured_keys.push_back(action.key);
		}
		auto state = GetStateFor(context);
		std::lock_guard<std::mutex> lock(state->mu);
		bool replaced = false;
		for (auto &b : state->bindings) {
			if (StringUtil::Lower(b.name) == StringUtil::Lower(binding.name)) {
				b.configured_keys = binding.configured_keys;
				replaced = true;
				break;
			}
		}
		if (!replaced) {
			state->bindings.push_back(binding);
		}
		break;
	}
	}
	SetOutputCardinality(output, 0);
}

// ---- odata_status() : real table function returning a single row ----------

unique_ptr<FunctionData> StatusBind(ClientContext &context, TableFunctionBindInput &input,
                                    vector<LogicalType> &return_types, vector<ODataColumnName> &names) {
	return_types.push_back(LogicalType::BOOLEAN);
	names.emplace_back("running");
	return_types.push_back(LogicalType::VARCHAR);
	names.emplace_back("address");
	return_types.push_back(LogicalType::VARCHAR);
	names.emplace_back("base_path");
	return_types.push_back(LogicalType::BOOLEAN);
	names.emplace_back("token_required");
	return_types.push_back(LogicalType::BIGINT);
	names.emplace_back("exposed_entities");
	return nullptr;
}

unique_ptr<GlobalTableFunctionState> StatusInit(ClientContext &context, TableFunctionInitInput &input) {
	return make_uniq<ODataGlobalState>();
}

void StatusExecute(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &global = data_p.global_state->Cast<ODataGlobalState>();
	if (global.done) {
		return;
	}
	global.done = true;

	auto state = ODataServerRegistry::Get().Find(*context.db);
	bool running = state ? state->running : false;
	std::string address =
	    state && !state->listen_url.empty() ? state->listen_url : (state ? state->started_address : "");
	std::string base_path = state ? state->base_path : "/odata";
	bool token_required = state ? !state->auth.token.empty() || !state->auth.jwt_secret.empty() : false;
	idx_t entity_count = state ? state->bindings.size() : 0;

	SetOutputCardinality(output, 1);
	output.data[0].SetValue(0, Value::BOOLEAN(running));
	output.data[1].SetValue(0, Value(address));
	output.data[2].SetValue(0, Value(base_path));
	output.data[3].SetValue(0, Value::BOOLEAN(token_required));
	output.data[4].SetValue(0, Value::BIGINT((int64_t)entity_count));
}

// ---- authorization policy functions --------------------------------------

enum class ODataPolicyKind { GRANT, REVOKE, CREDENTIAL, RLS };

struct ODataPolicyData : TableFunctionData {
	ODataPolicyKind kind;
	std::string user;
	std::string entity;
	std::string privilege;
	std::string tenant;
	shared_ptr<DatabaseInstance> db;
};

unique_ptr<FunctionData> PolicyBind(ClientContext &context, ODataPolicyKind kind, TableFunctionBindInput &input,
                                    vector<LogicalType> &return_types, vector<ODataColumnName> &names) {
	auto result = make_uniq<ODataPolicyData>();
	result->kind = kind;
	result->db = context.db;
	if (!input.inputs.empty()) {
		result->user = input.inputs[0].ToString();
	}
	if (input.inputs.size() > 1) {
		result->entity = input.inputs[1].ToString();
	}
	if (input.inputs.size() > 2) {
		if (kind == ODataPolicyKind::CREDENTIAL) {
			result->tenant = input.inputs[2].ToString();
		} else {
			result->privilege = input.inputs[2].ToString();
		}
	}
	auto it = input.named_parameters.find("tenant");
	if (it != input.named_parameters.end() && !it->second.IsNull()) {
		result->tenant = it->second.ToString();
	}
	return_types.push_back(LogicalType::BOOLEAN);
	names.emplace_back("Success");
	return std::move(result);
}

void PolicyExecute(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	SetOutputCardinality(output, 0);
	auto &policy = data_p.bind_data->Cast<ODataPolicyData>();
	auto state = GetStateFor(context);
	std::lock_guard<std::mutex> lock(state->mu);
	switch (policy.kind) {
	case ODataPolicyKind::GRANT:
	case ODataPolicyKind::REVOKE: {
		if (policy.user.empty() || policy.entity.empty() || policy.privilege.empty()) {
			throw InvalidInputException("odata_grant/odata_revoke require user, entity and privilege");
		}
		auto privilege = duckdb_odata::ToLower(policy.privilege);
		if (privilege != "select" && privilege != "insert" && privilege != "update" && privilege != "delete" &&
		    privilege != "*") {
			throw InvalidInputException("unsupported OData privilege '" + policy.privilege + "'");
		}
		if (privilege == "select") {
			privilege = "SELECT";
		} else if (privilege == "insert") {
			privilege = "INSERT";
		} else if (privilege == "update") {
			privilege = "UPDATE";
		} else if (privilege == "delete") {
			privilege = "DELETE";
		} else {
			privilege = "*";
		}
		auto user = duckdb_odata::ToLower(policy.user);
		auto target = duckdb_odata::ToLower(policy.entity);
		if (policy.kind == ODataPolicyKind::GRANT) {
			state->grants[user].insert(privilege + "@" + target);
		} else {
			state->grants[user].erase(privilege + "@" + target);
		}
		break;
	}
	case ODataPolicyKind::CREDENTIAL: {
		if (policy.user.empty() || policy.entity.empty()) {
			throw InvalidInputException("odata_credential requires a user and a secret");
		}
		duckdb_odata::AuthCredential credential {policy.user, policy.entity, policy.tenant};
		for (auto &existing : state->credentials) {
			if (duckdb_odata::ToLower(existing.user) == duckdb_odata::ToLower(policy.user) &&
			    existing.secret == policy.entity) {
				existing = credential;
				return;
			}
		}
		state->credentials.push_back(std::move(credential));
		break;
	}
	case ODataPolicyKind::RLS: {
		if (policy.user.empty() || policy.entity.empty()) {
			throw InvalidInputException("odata_rls requires an entity and a column");
		}
		duckdb_odata::RowPolicy row_policy {policy.user, policy.entity};
		for (auto &existing : state->row_policies) {
			if (duckdb_odata::ToLower(existing.entity) == duckdb_odata::ToLower(row_policy.entity)) {
				existing = row_policy;
				return;
			}
		}
		state->row_policies.push_back(std::move(row_policy));
		break;
	}
	}
}

unique_ptr<GlobalTableFunctionState> PolicyInit(ClientContext &context, TableFunctionInitInput &input) {
	return make_uniq<ODataGlobalState>();
}

void RegisterOptions(DatabaseInstance &db) {
	auto &config = DBConfig::GetConfig(db);
	config.AddExtensionOption("odata_max_top", "Maximum value allowed for $top", LogicalType::BIGINT,
	                          Value::BIGINT(10000));
	config.AddExtensionOption("odata_max_filter_depth", "Maximum nesting depth of $filter", LogicalType::BIGINT,
	                          Value::BIGINT(64));
	config.AddExtensionOption("odata_max_expand_depth", "Maximum navigation expand depth (v0.3: 1)",
	                          LogicalType::BIGINT, Value::BIGINT(1));
	config.AddExtensionOption("odata_max_response_bytes", "Maximum response body size in bytes", LogicalType::BIGINT,
	                          Value::BIGINT(104857600));
	config.AddExtensionOption("odata_query_timeout_ms", "Query timeout in ms (0 = disabled)", LogicalType::BIGINT,
	                          Value::BIGINT(0));
	config.AddExtensionOption("odata_page_size", "Default OData server-driven page size (0 = disabled)",
	                          LogicalType::BIGINT, Value::BIGINT(0));
	config.AddExtensionOption("odata_max_concurrent_queries", "Maximum concurrent OData queries (0 = disabled)",
	                          LogicalType::BIGINT, Value::BIGINT(0));
	config.AddExtensionOption("odata_streaming", "Stream entity collections as HTTP chunks", LogicalType::BOOLEAN,
	                          Value::BOOLEAN(true));
}

void LoadInternal(ExtensionLoader &loader) {
	RegisterOptions(loader.GetDatabaseInstance());

	// odata_serve(): no-arg (defaults: localhost on a free port, auto token)
	// and single-address overloads; both accept the v0.2 named params below.
	std::initializer_list<std::pair<const char *, LogicalType>> serve_params = {
	    {"token", LogicalType::VARCHAR},    {"read_only", LogicalType::BOOLEAN}, {"base_path", LogicalType::VARCHAR},
	    {"database", LogicalType::VARCHAR}, {"auth", LogicalType::VARCHAR},      {"jwt_secret", LogicalType::VARCHAR},
	    {"streaming", LogicalType::BOOLEAN}};
	TableFunction serve0("odata_serve", {}, ServeExecute, ServeBind, CommonInit);
	AddNamedParameters(serve0, serve_params);
	TableFunction serve1("odata_serve", {LogicalType::VARCHAR}, ServeExecute, ServeBind, CommonInit);
	AddNamedParameters(serve1, serve_params);
	TableFunctionSet serve_set("odata_serve");
	serve_set.AddFunction(serve0);
	serve_set.AddFunction(serve1);
	loader.RegisterFunction(serve_set);

	std::initializer_list<std::pair<const char *, LogicalType>> proxy_params = {
	    {"token", LogicalType::VARCHAR},     {"read_only", LogicalType::BOOLEAN},
	    {"base_path", LogicalType::VARCHAR}, {"database", LogicalType::VARCHAR},
	    {"auth", LogicalType::VARCHAR},      {"jwt_secret", LogicalType::VARCHAR},
	    {"streaming", LogicalType::BOOLEAN}, {"remote_token", LogicalType::VARCHAR}};
	TableFunction proxy1("odata_proxy", {LogicalType::VARCHAR}, ProxyExecute, ProxyBind, CommonInit);
	AddNamedParameters(proxy1, proxy_params);
	TableFunction proxy2("odata_proxy", {LogicalType::VARCHAR, LogicalType::VARCHAR}, ProxyExecute, ProxyBind,
	                     CommonInit);
	AddNamedParameters(proxy2, proxy_params);
	TableFunction proxy3("odata_proxy", {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
	                     ProxyExecute, ProxyBind, CommonInit);
	AddNamedParameters(proxy3, proxy_params);
	TableFunctionSet proxy_set("odata_proxy");
	proxy_set.AddFunction(proxy1);
	proxy_set.AddFunction(proxy2);
	proxy_set.AddFunction(proxy3);
	loader.RegisterFunction(proxy_set);

	TableFunction stop("odata_stop", {}, ActionExecute, StopBind, CommonInit);
	loader.RegisterFunction(stop);

	TableFunction expose("odata_expose", {LogicalType::VARCHAR}, ExposeExecute, ExposeBind, CommonInit);
	AddNamedParameters(expose, {{"columns", LogicalType::LIST(LogicalType::VARCHAR)}});
	loader.RegisterFunction(expose);

	TableFunction expose_schema("odata_expose_schema", {LogicalType::VARCHAR}, ExposeSchemaExecute, ExposeBind,
	                            CommonInit);
	loader.RegisterFunction(expose_schema);

	TableFunction entity("odata_entity", {LogicalType::VARCHAR}, ActionExecute, EntityBind, CommonInit);
	AddNamedParameters(entity, {{"key", LogicalType::VARCHAR}, {"keys", LogicalType::LIST(LogicalType::VARCHAR)}});
	loader.RegisterFunction(entity);

	TableFunction navigation("odata_navigation", {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
	                         NavigationExecute, NavigationBind, CommonInit);
	AddNamedParameters(navigation, {{"source_columns", LogicalType::LIST(LogicalType::VARCHAR)},
	                                {"target_columns", LogicalType::LIST(LogicalType::VARCHAR)},
	                                {"cardinality", LogicalType::VARCHAR}});
	loader.RegisterFunction(navigation);

	TableFunction status("odata_status", {}, StatusExecute, StatusBind, StatusInit);
	loader.RegisterFunction(status);

	TableFunction grant(
	    "odata_grant", {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR}, PolicyExecute,
	    [](ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
	       vector<ODataColumnName> &names) { return PolicyBind(context, ODataPolicyKind::GRANT, input, types, names); },
	    PolicyInit);
	loader.RegisterFunction(grant);

	TableFunction revoke(
	    "odata_revoke", {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR}, PolicyExecute,
	    [](ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
	       vector<ODataColumnName> &names) {
		    return PolicyBind(context, ODataPolicyKind::REVOKE, input, types, names);
	    },
	    PolicyInit);
	loader.RegisterFunction(revoke);

	TableFunction credential(
	    "odata_credential", {LogicalType::VARCHAR, LogicalType::VARCHAR}, PolicyExecute,
	    [](ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
	       vector<ODataColumnName> &names) {
		    return PolicyBind(context, ODataPolicyKind::CREDENTIAL, input, types, names);
	    },
	    PolicyInit);
	AddNamedParameters(credential, {{"tenant", LogicalType::VARCHAR}});
	loader.RegisterFunction(credential);

	TableFunction credential3(
	    "odata_credential", {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR}, PolicyExecute,
	    [](ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
	       vector<ODataColumnName> &names) {
		    return PolicyBind(context, ODataPolicyKind::CREDENTIAL, input, types, names);
	    },
	    PolicyInit);
	loader.RegisterFunction(credential3);

	TableFunction rls(
	    "odata_rls", {LogicalType::VARCHAR, LogicalType::VARCHAR}, PolicyExecute,
	    [](ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
	       vector<ODataColumnName> &names) { return PolicyBind(context, ODataPolicyKind::RLS, input, types, names); },
	    PolicyInit);
	loader.RegisterFunction(rls);

	loader.RegisterFunction(ScalarFunction("__internal_odata_compile_filter", {LogicalType::VARCHAR},
	                                       LogicalType::VARCHAR, InternalCompileFilter));
}

} // namespace

void ODataExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}

std::string ODataExtension::Name() {
	return "odata";
}

std::string ODataExtension::Version() const {
	return "0.3.0";
}

} // namespace duckdb

extern "C" {

DUCKDB_EXTENSION_API void odata_duckdb_cpp_init(duckdb::ExtensionLoader &loader) {
	duckdb::LoadInternal(loader);
}
}
