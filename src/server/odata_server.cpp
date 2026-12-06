#include "server/odata_server.hpp"

#include "auth/auth.hpp"
#include "common/string_util.hpp"
#include "compiler/sql_compiler.hpp"
#include "execution/write_executor.hpp"
#include "execution/result_serializer.hpp"
#include "metadata/metadata_generator.hpp"
#include "parser/odata_parser.hpp"
#include "server/http_server.hpp"
#include "transport/local/local_executor.hpp"
#include "transport/quack/quack_executor.hpp"

#include "duckdb.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"

#include <cctype>
#include <chrono>
#include <ctime>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>

namespace duckdb_odata {

using duckdb::Connection;
using duckdb::DatabaseInstance;

ODataServerRegistry &ODataServerRegistry::Get() {
	static ODataServerRegistry registry;
	return registry;
}

std::shared_ptr<ODataServerState> ODataServerRegistry::GetOrCreate(duckdb::DatabaseInstance &db) {
	std::lock_guard<std::mutex> lock(mu);
	auto it = states.find(&db);
	if (it != states.end()) {
		return it->second;
	}
	auto state = std::make_shared<ODataServerState>(db);
	states[&db] = state;
	return state;
}

std::shared_ptr<ODataServerState> ODataServerRegistry::Find(duckdb::DatabaseInstance &db) {
	std::lock_guard<std::mutex> lock(mu);
	auto it = states.find(&db);
	if (it != states.end()) {
		return it->second;
	}
	return nullptr;
}

namespace {

HttpResponse MakeError(int status, const std::string &code, const std::string &message) {
	HttpResponse resp;
	resp.status = status;
	resp.headers["Content-Type"] = "application/json";
	resp.body = "{\"error\":{\"code\":\"" + code + "\",\"message\":\"" + JsonEscape(message) + "\"}}";
	return resp;
}

HttpResponse MakeJson(int status, const std::string &body) {
	HttpResponse resp;
	resp.status = status;
	resp.headers["Content-Type"] = "application/json;odata.metadata=minimal;charset=utf-8";
	resp.headers["OData-Version"] = "4.0";
	resp.body = body;
	return resp;
}

std::string EntityContextUri(const std::string &base_path, const std::string &entity_name, bool single_entity) {
	std::string ctx = base_path + "/$metadata#" + entity_name;
	if (single_entity) {
		ctx += "/$entity";
	}
	return ctx;
}

// Parse an absolute address "http://host:port[/path]".
// An empty address means the default: localhost on a free port.
bool ParseAddress(const std::string &address, std::string &host, int &port, std::string &path) {
	host = "0.0.0.0";
	port = 8080;
	path = "/odata";
	std::string a = address;
	if (a.empty()) {
		host = "localhost";
		port = 0; // OS assigns a free port
		return true;
	}
	auto scheme = a.find("://");
	if (scheme != std::string::npos) {
		a = a.substr(scheme + 3);
	}
	auto slash = a.find('/');
	std::string hostport = slash == std::string::npos ? a : a.substr(0, slash);
	std::string rest = slash == std::string::npos ? "" : a.substr(slash + 1);
	auto colon = hostport.rfind(':');
	if (colon != std::string::npos && hostport.find(']') == std::string::npos) {
		std::string port_str = hostport.substr(colon + 1);
		try {
			port = std::stoi(port_str);
		} catch (...) {
			return false;
		}
		hostport = hostport.substr(0, colon);
	}
	if (!hostport.empty()) {
		host = hostport;
	}
	if (!rest.empty()) {
		path = "/" + rest;
	}
	return true;
}

// %-decode and split "/odata/customers(1)" style paths
struct Route {
	bool service_doc = false;
	bool metadata = false;
	bool health = false;
	bool invalid_key = false;
	std::string entity;
	std::vector<std::string> keys;
	std::string rest; // remaining path (future: navigation)
};

Route ParseRoute(const std::string &base_path, const std::string &full_path) {
	Route route;
	std::string path = full_path;
	if (path == "/health") {
		route.health = true;
		return route;
	}
	if (path == "/") {
		route.service_doc = true;
		return route;
	}
	auto base = base_path;
	if (base.empty()) {
		base = "/";
	}
	if (base != "/") {
		if (ToLower(path).find(ToLower(base)) != 0) {
			return route;
		}
		path = path.substr(base.size());
		if (path.empty() || path[0] != '/') {
			if (!path.empty()) {
				return route;
			}
			path = "/";
		}
	}
	if (path == "/") {
		route.service_doc = true;
		return route;
	}
	if (path == "/$metadata") {
		route.metadata = true;
		return route;
	}
	if (path[0] != '/') {
		return route;
	}
	std::string remaining = path.substr(1);
	size_t i = 0;
	while (i < remaining.size() && remaining[i] != '(' && remaining[i] != '/') {
		i++;
	}
	route.entity = remaining.substr(0, i);
	if (i >= remaining.size()) {
		return route;
	}
	if (remaining[i] == '(') {
		size_t close = std::string::npos;
		bool quoted = false;
		for (size_t j = i + 1; j < remaining.size(); j++) {
			if (remaining[j] == '\'') {
				if (quoted && j + 1 < remaining.size() && remaining[j + 1] == '\'') {
					j++;
				} else {
					quoted = !quoted;
				}
			} else if (!quoted && remaining[j] == ')') {
				close = j;
				break;
			}
		}
		if (close == std::string::npos) {
			route.invalid_key = true;
			return route;
		}
		std::string key_part = remaining.substr(i + 1, close - i - 1);
		for (auto &part : SplitTopLevel(key_part, ',')) {
			if (!part.empty()) {
				route.keys.push_back(part);
			}
		}
		route.rest = remaining.substr(close + 1);
		route.invalid_key = key_part.empty() || !route.rest.empty();
		return route;
	}
	route.rest = remaining.substr(i);
	if (!route.rest.empty()) {
		route.rest = route.rest.substr(1);
		if (!route.rest.empty()) {
			route.keys.push_back(route.rest);
		}
	}
	return route;
}

bool IsSystemOption(const std::string &name) {
	return name == "$select" || name == "$filter" || name == "$orderby" || name == "$top" || name == "$skip" ||
	       name == "$count" || name == "$format" || name == "$skiptoken" || name == "$expand";
}

// `$select=nav/child/grandchild` implicitly expands the navigation chain and
// selects `grandchild` on the deepest entity.
void ApplyNestedSelect(std::vector<ExpandItem> &expands, const std::vector<std::string> &path, int64_t max_depth) {
	if (path.size() < 2) {
		throw ODataParseException("nested $select needs a navigation path");
	}
	if (static_cast<int64_t>(path.size()) - 1 > max_depth) {
		throw ODataParseException("nested $select exceeds odata_max_expand_depth");
	}
	std::vector<ExpandItem> *level = &expands;
	ExpandItem *parent = nullptr;
	for (size_t i = 0; i + 1 < path.size(); i++) {
		auto name = Trim(path[i]);
		if (name.empty()) {
			throw ODataParseException("empty navigation name in nested $select");
		}
		ExpandItem *found = nullptr;
		for (auto &item : *level) {
			if (ToLower(item.name) == ToLower(name)) {
				found = &item;
				break;
			}
		}
		if (!found) {
			level->push_back(ExpandItem {name, {}, {}});
			found = &level->back();
		}
		parent = found;
		level = &found->expand;
	}
	auto field = Trim(path.back());
	if (field.empty()) {
		throw ODataParseException("empty property in nested $select");
	}
	parent->select.push_back(field);
}

bool FilterWithinDepth(const std::string &filter, int64_t max_depth) {
	if (max_depth < 0) {
		return true;
	}
	int64_t depth = 0;
	bool quote = false;
	for (size_t i = 0; i < filter.size(); i++) {
		if (filter[i] == '\'' && (i + 1 >= filter.size() || filter[i + 1] != '\'')) {
			quote = !quote;
		} else if (!quote && filter[i] == '(') {
			if (++depth > max_depth) {
				return false;
			}
		} else if (!quote && filter[i] == ')' && depth > 0) {
			depth--;
		}
	}
	return true;
}

EdmEntity ApplyColumnPolicy(EdmEntity entity, const EntityBinding &binding) {
	if (binding.configured_columns.empty()) {
		return entity;
	}
	std::vector<EdmProperty> allowed;
	for (auto &property : entity.properties) {
		for (auto &column : binding.configured_columns) {
			if (ToLower(property.name) == ToLower(column)) {
				allowed.push_back(property);
				break;
			}
		}
	}
	entity.properties = std::move(allowed);
	entity.has_key = false;
	for (auto &property : entity.properties) {
		if (property.is_key) {
			entity.has_key = true;
			break;
		}
	}
	return entity;
}

// Normalize composite keys: both `(1,'A')` and `(id=1,tenant='A')` are accepted.
std::vector<std::string> NormalizeKeyValue(const EdmEntity &entity, const std::vector<std::string> &raw) {
	std::vector<const EdmProperty *> keys;
	for (auto &prop : entity.properties) {
		if (prop.is_key) {
			keys.push_back(&prop);
		}
	}
	if (keys.empty()) {
		throw ODataParseException("entity '" + entity.name + "' has no key configured");
	}
	bool named = false;
	for (auto &part : raw) {
		if (part.find('=') != std::string::npos) {
			named = true;
			break;
		}
	}
	if (!named) {
		if (raw.size() != keys.size()) {
			throw ODataParseException("key lookup expects " + std::to_string(keys.size()) + " key value(s), got " +
			                          std::to_string(raw.size()));
		}
		return raw;
	}
	std::vector<std::string> values(keys.size());
	std::vector<bool> filled(keys.size(), false);
	for (auto &part : raw) {
		auto eq = part.find('=');
		if (eq == std::string::npos) {
			throw ODataParseException("mixed named and positional composite keys are not allowed");
		}
		auto name = Trim(part.substr(0, eq));
		bool found = false;
		for (size_t i = 0; i < keys.size(); i++) {
			if (ToLower(keys[i]->name) == ToLower(name)) {
				values[i] = Trim(part.substr(eq + 1));
				filled[i] = true;
				found = true;
				break;
			}
		}
		if (!found) {
			throw ODataParseException("'" + name + "' is not a key of entity '" + entity.name + "'");
		}
	}
	for (size_t i = 0; i < filled.size(); i++) {
		if (!filled[i]) {
			throw ODataParseException("missing key value for '" + keys[i]->name + "'");
		}
	}
	return values;
}

// Remember the ordering-key values of the last emitted row so the next page
// can continue after it without relying on a numeric OFFSET.
void TrackCursor(duckdb::QueryResult &result, duckdb::DataChunk &chunk, const std::vector<std::string> &columns,
                 std::vector<std::string> &values) {
	if (columns.empty() || chunk.size() == 0) {
		return;
	}
	auto row = chunk.size() - 1;
	values.clear();
	for (auto &name : columns) {
		auto index = FindColumnIndex(result, name);
		values.push_back(index < chunk.ColumnCount() ? chunk.GetValue(index, row).ToString() : "");
	}
}

std::string NextLink(const std::string &path, const std::string &raw_query, int64_t next_skip,
                     const std::string &token) {
	std::string query;
	for (auto &pair : ParseQueryString(raw_query)) {
		auto name = ToLower(pair.first);
		if (name == "$skip" || name == "$skiptoken") {
			continue;
		}
		if (!query.empty()) {
			query += "&";
		}
		query += UrlEncode(pair.first) + "=" + UrlEncode(pair.second);
	}
	if (!query.empty()) {
		query += "&";
	}
	if (!token.empty()) {
		return path + "?" + query + "$skiptoken=" + token;
	}
	return path + "?" + query + "$skip=" + std::to_string(next_skip);
}

// Immutable-per-request copy of the server state: avoids holding `mu` for the
// duration of a query while still seeing a consistent policy snapshot.
struct RequestConfig {
	AuthConfig auth;
	std::vector<AuthCredential> credentials;
	std::map<std::string, std::set<std::string>> grants;
	std::vector<RowPolicy> row_policies;
	std::vector<EntityBinding> bindings;
	std::string base_path;
	std::string database;
	RemoteBackendConfig remote;
	bool read_only = true;
	bool streaming = true;
	int64_t max_top = 10000;
	int64_t max_filter_depth = 64;
	int64_t max_expand_depth = 1;
	int64_t max_response_bytes = 104857600;
	int64_t query_timeout_ms = 0;
	int64_t page_size = 0;
	int64_t max_concurrent_queries = 0;
};

RequestConfig SnapshotConfig(ODataServerState &state) {
	RequestConfig cfg;
	std::lock_guard<std::mutex> lock(state.mu);
	cfg.auth = state.auth;
	cfg.credentials = state.credentials;
	cfg.grants = state.grants;
	cfg.row_policies = state.row_policies;
	cfg.bindings = state.bindings;
	cfg.base_path = state.base_path;
	cfg.database = state.database;
	cfg.remote = state.remote;
	cfg.read_only = state.read_only;
	cfg.streaming = state.streaming;
	cfg.max_top = state.max_top;
	cfg.max_filter_depth = state.max_filter_depth;
	cfg.max_expand_depth = state.max_expand_depth;
	cfg.max_response_bytes = state.max_response_bytes;
	cfg.query_timeout_ms = state.query_timeout_ms;
	cfg.page_size = state.page_size;
	cfg.max_concurrent_queries = state.max_concurrent_queries;
	return cfg;
}

// Empty grants == v0.1 compatibility (no policy configured). Once grants exist
// for any entity, access is denied unless user/entity (or a wildcard) matches.
bool GrantAllows(const RequestConfig &cfg, const AuthIdentity &identity, const std::string &entity,
                 const std::string &privilege) {
	if (cfg.grants.empty()) {
		return true;
	}
	auto has_privilege = [&](const std::string &user, const std::string &target) {
		auto it = cfg.grants.find(user);
		if (it == cfg.grants.end()) {
			return false;
		}
		auto &entries = it->second;
		return entries.count(privilege + "@" + target) > 0 || entries.count(privilege + "@*") > 0 ||
		       entries.count(std::string("*") + "@" + target) > 0 || entries.count("*@*") > 0;
	};
	return has_privilege(ToLower(identity.user), ToLower(entity)) || has_privilege("*", ToLower(entity)) ||
	       has_privilege(ToLower(identity.user), "*") || has_privilege("*", "*");
}

std::string PrivilegeForMethod(const std::string &method) {
	if (method == "POST") {
		return "INSERT";
	}
	if (method == "PUT" || method == "PATCH") {
		return "UPDATE";
	}
	if (method == "DELETE") {
		return "DELETE";
	}
	return "SELECT";
}

// Build a tenant predicate from the configured row policies and the identity
// produced by authentication. Column names are checked against the exposed
// entity model before being quoted into SQL.
bool BuildRowFilter(const RequestConfig &cfg, const AuthIdentity &identity, const EdmEntity &entity,
                    std::string &predicate, std::string &error, const std::string &qualifier = "") {
	for (auto &policy : cfg.row_policies) {
		if (ToLower(policy.entity) != ToLower(entity.name)) {
			continue;
		}
		auto column = ToLower(policy.column);
		bool found = false;
		for (auto &property : entity.properties) {
			if (ToLower(property.name) == column) {
				found = true;
				break;
			}
		}
		if (!found) {
			error = "row policy column '" + policy.column + "' is not exposed on entity '" + entity.name + "'";
			return false;
		}
		if (identity.tenant.empty()) {
			error = "tenant identity is required for row-level security on entity '" + entity.name + "'";
			return false;
		}
		if (!predicate.empty()) {
			predicate += " AND ";
		}
		predicate += qualifier + QuoteIdentifier(policy.column) + " = " + QuoteStringLiteral(identity.tenant);
	}
	return true;
}

std::unique_ptr<duckdb::QueryResult> ExecuteCompiled(duckdb::Connection &con, const RequestConfig &cfg,
                                                     const CompiledQuery &compiled) {
	if (cfg.remote.enabled) {
		QuackExecutor executor(cfg.remote.endpoint, cfg.remote.alias, cfg.remote.token);
		return executor.Execute(con, compiled, cfg.query_timeout_ms);
	}
	LocalDuckDBExecutor executor;
	return executor.Execute(con, compiled, cfg.query_timeout_ms);
}

} // namespace

// start/stop implementations (socket backend)
bool StartODataServer(ODataServerState &state, const ODataServeConfig &config, std::string &error) {
	std::lock_guard<std::mutex> lock(state.mu);
	if (state.running) {
		error = "server is already running";
		return false;
	}
	AuthScheme scheme;
	if (!ParseAuthScheme(config.auth_scheme, scheme)) {
		error = "unknown authentication scheme '" + config.auth_scheme + "'";
		return false;
	}
	std::string host;
	int port = 0;
	std::string path;
	if (!ParseAddress(config.address, host, port, path)) {
		error = "invalid server address: '" + config.address + "'";
		return false;
	}
	auto server = std::make_shared<SocketHttpServer>();
	if (!server->Start(host, port,
	                   [&state](const HttpRequest &request) { return HandleODataRequest(state, request); })) {
		error = "could not bind to " + host + ":" + std::to_string(port);
		return false;
	}
	port = server->GetBoundPort();
	if (host == "0.0.0.0" || host == "::") {
		state.listen_url = "http://localhost:" + std::to_string(port);
		state.listen_uri = "odata:localhost";
	} else {
		state.listen_url = "http://" + host + ":" + std::to_string(port);
		state.listen_uri = "odata:" + host;
	}
	state.host = host;
	state.port = port;
	state.base_path = config.base_path.empty() ? path : config.base_path;
	state.auth.scheme = scheme;
	state.auth.token = config.token;
	state.auth.jwt_secret = config.jwt_secret;
	state.read_only = config.read_only;
	state.database = config.database;
	state.streaming = config.streaming;
	state.remote = config.remote;
	state.max_top = config.max_top;
	state.max_filter_depth = config.max_filter_depth;
	state.max_expand_depth = config.max_expand_depth;
	state.max_response_bytes = config.max_response_bytes;
	state.query_timeout_ms = config.query_timeout_ms;
	state.page_size = config.page_size;
	state.max_concurrent_queries = config.max_concurrent_queries;
	state.active_queries = 0;
	state.server = server;
	state.running = true;
	state.started_at = "now";
	state.started_address = config.address.empty() ? state.listen_url : config.address;
	return true;
}

void StopODataServer(ODataServerState &state) {
	std::lock_guard<std::mutex> lock(state.mu);
	if (state.server) {
		state.server->Stop();
		state.server.reset();
	}
	state.running = false;
}

HttpResponse HandleODataRequest(ODataServerState &state, const HttpRequest &request) {
	auto cfg = SnapshotConfig(state);
	const bool writing =
	    request.method == "POST" || request.method == "PATCH" || request.method == "PUT" || request.method == "DELETE";

	// Authentication always runs before routing / parsing / SQL (2.7.1).
	auto identity = AuthenticateRequest(request, cfg.auth, cfg.credentials);
	if (!identity.authenticated) {
		auto response = MakeError(401, "Unauthorized", "missing or invalid credentials");
		response.headers["WWW-Authenticate"] =
		    AuthSchemeName(cfg.auth.scheme) == "basic" ? "Basic realm=\"odata\"" : "Bearer";
		return response;
	}
	if (request.method != "GET" && (!writing || cfg.read_only)) {
		return MakeError(405, "MethodNotAllowed", "write method disabled or unsupported");
	}
	auto route = ParseRoute(cfg.base_path, request.path);
	if (writing && (route.health || route.service_doc || route.metadata || route.entity.empty())) {
		return MakeError(405, "MethodNotAllowed", "writes require an entity resource");
	}
	if (writing && route.invalid_key) {
		return MakeError(400, "InvalidKey", "invalid key route");
	}
	if (route.health) {
		return MakeJson(200, "{\"status\":\"ok\"}");
	}
	if (cfg.bindings.empty()) {
		return MakeError(404, "NotFound", "no entity sets are exposed (call odata_expose first)");
	}

	duckdb::Connection con(state.db);
	if (!cfg.database.empty()) {
		auto use_result = con.Query("USE " + QuoteIdentifier(cfg.database));
		if (use_result->HasError()) {
			return MakeError(500, "InvalidDatabase", use_result->GetError());
		}
	}

	if (route.service_doc) {
		MetadataGenerator gen(con);
		std::string body = "{\"@odata.context\":\"" + JsonEscape(cfg.base_path + "/$metadata") + "\",\"value\":[";
		bool first = true;
		for (auto &e : cfg.bindings) {
			if (!GrantAllows(cfg, identity, e.name, "SELECT")) {
				continue;
			}
			try {
				gen.BuildEntity(e);
			} catch (...) {
				continue;
			}
			if (!first) {
				body += ",";
			}
			first = false;
			body += "{\"name\":\"" + JsonEscape(e.name) + "\",\"kind\":\"EntitySet\",\"url\":\"" + JsonEscape(e.name) +
			        "\"}";
		}
		body += "]}";
		return MakeJson(200, body);
	}

	if (route.metadata) {
		MetadataGenerator gen(con);
		EdmModel model;
		for (auto &e : cfg.bindings) {
			if (!GrantAllows(cfg, identity, e.name, "SELECT")) {
				continue;
			}
			try {
				model.entities.push_back(ApplyColumnPolicy(gen.BuildEntity(e), e));
			} catch (const ODataParseException &) {
				// a bound table that no longer resolves: skip it in metadata
			}
		}
		HttpResponse resp;
		resp.status = 200;
		resp.headers["Content-Type"] = "application/xml";
		resp.headers["OData-Version"] = "4.0";
		resp.body = GenerateEdmx(model);
		return resp;
	}

	if (route.entity.empty()) {
		return MakeError(404, "NotFound", "resource not found");
	}
	const EntityBinding *found = nullptr;
	for (auto &b : cfg.bindings) {
		if (ToLower(b.name) == ToLower(route.entity)) {
			found = &b;
			break;
		}
	}
	if (!found) {
		return MakeError(404, "NotFound", "entity set '" + route.entity + "' is not exposed");
	}
	if (!GrantAllows(cfg, identity, found->name, PrivilegeForMethod(request.method))) {
		return MakeError(403, "Forbidden", "no grant for entity set '" + found->name + "'");
	}

	auto active = state.active_queries.fetch_add(1);
	if (cfg.max_concurrent_queries > 0 && active >= cfg.max_concurrent_queries) {
		state.active_queries.fetch_sub(1);
		return MakeError(503, "ServerBusy", "maximum concurrent OData queries exceeded");
	}
	struct QuerySlot {
		std::atomic<int64_t> &counter;
		~QuerySlot() {
			counter.fetch_sub(1);
		}
	} query_slot {state.active_queries};

	ODataQuery query;
	std::string filter_text;
	query.entity_set = found->name;
	for (auto &kv : request.query) {
		if (!kv.first.empty() && kv.first[0] == '$' && !IsSystemOption(kv.first)) {
			return MakeError(400, "InvalidQuery", "unsupported system query option '" + kv.first + "'");
		}
	}
	try {
		for (auto &kv : request.query) {
			if (kv.first == "$expand") {
				query.expand = ParseExpand(kv.second, cfg.max_expand_depth);
			}
		}
		for (auto &kv : request.query) {
			if (kv.first == "$select") {
				for (auto &item : ParseSelect(kv.second)) {
					auto path = SplitTopLevel(item, '/');
					if (path.size() == 1) {
						query.select.push_back(Trim(item));
					} else {
						ApplyNestedSelect(query.expand, path, cfg.max_expand_depth);
					}
				}
			} else if (kv.first == "$filter") {
				filter_text = kv.second;
				if (!FilterWithinDepth(filter_text, cfg.max_filter_depth)) {
					throw ODataParseException("$filter exceeds odata_max_filter_depth");
				}
				query.filter = ParseFilter(kv.second);
			} else if (kv.first == "$orderby") {
				query.order_by = ParseOrderBy(kv.second);
			} else if (kv.first == "$top") {
				query.top = ParseNonNegativeInt("top", kv.second);
			} else if (kv.first == "$skip") {
				query.skip = ParseNonNegativeInt("skip", kv.second);
			} else if (kv.first == "$count") {
				query.count = ParseBooleanOption("count", kv.second);
			} else if (kv.first == "$skiptoken") {
				query.skiptoken = kv.second;
				query.cursor_values = DecodeCursor(kv.second);
				if (query.cursor_values.empty()) {
					throw ODataParseException("invalid $skiptoken");
				}
				query.skip = -1; // the token replaces numeric skip
			}
		}
	} catch (const ODataParseException &e) {
		return MakeError(400, "InvalidQuery", e.what());
	}

	MetadataGenerator gen(con);
	EdmModel model;
	EdmEntity entity;
	try {
		for (auto &binding : cfg.bindings) {
			try {
				model.entities.push_back(ApplyColumnPolicy(gen.BuildEntity(binding), binding));
			} catch (const ODataParseException &) {
				// a stale binding must not break other entity sets
			}
		}
		for (auto &candidate : model.entities) {
			if (ToLower(candidate.name) == ToLower(found->name)) {
				entity = candidate;
				break;
			}
		}
		if (entity.name.empty()) {
			throw ODataParseException("entity set '" + found->name + "' could not be resolved");
		}
	} catch (const ODataParseException &e) {
		return MakeError(404, "NotFound", e.what());
	}
	std::string qualifier = query.expand.empty() ? "" : QuoteIdentifier("__odata_src") + ".";
	std::string row_filter;
	std::string policy_error;
	if (!BuildRowFilter(cfg, identity, entity, row_filter, policy_error, qualifier)) {
		if (policy_error.find("tenant identity") != std::string::npos) {
			return MakeError(403, "Forbidden", policy_error);
		}
		return MakeError(500, "InvalidPolicy", policy_error);
	}

	if (writing) {
		return ExecuteWrite(con, request, entity, route.keys, cfg.base_path);
	}

	// key lookup
	if (!route.keys.empty()) {
		if (!entity.has_key) {
			return MakeError(400, "EntityHasNoKey", "entity set '" + entity.name + "' has no key configured");
		}
		std::vector<std::string> key_values;
		try {
			key_values = NormalizeKeyValue(entity, route.keys);
		} catch (const ODataParseException &e) {
			return MakeError(400, "InvalidKey", e.what());
		}
		CompiledQuery compiled;
		try {
			SqlCompiler compiler;
			compiled = compiler.CompileByKey(query, entity, key_values, row_filter, &model);
		} catch (const ODataParseException &e) {
			return MakeError(400, "InvalidQuery", e.what());
		}
		auto result = ExecuteCompiled(con, cfg, compiled);
		if (result->HasError()) {
			return MakeError(500, "InternalError", result->GetError());
		}
		auto skip_columns = compiled.cursor_columns;
		std::string members;
		if (!SerializeFirstRowMembers(*result, members, skip_columns, compiled.expands)) {
			return MakeError(404, "NotFound", "entity with key not found");
		}
		std::string body = "{\"@odata.context\":\"" + JsonEscape(EntityContextUri(cfg.base_path, entity.name, true)) +
		                   "\"," + members + "}";
		return MakeJson(200, body);
	}

	// collection query
	bool server_paged = false;
	if (cfg.page_size > 0 && query.top < 0) {
		query.top = cfg.page_size;
		server_paged = true;
	}
	const bool emit_count = query.count;
	const int64_t requested_top = query.top;
	const int64_t current_skip = query.skip < 0 ? 0 : query.skip;
	// A window COUNT is computed in the same query as the rows, so the count
	// and the page always observe the same snapshot. When server paging is on,
	// the hidden count also replaces the second COUNT query used for nextLink.
	const bool need_count = query.count || server_paged;
	query.count = need_count;
	// Server-driven paging uses an opaque tuple cursor instead of a numeric
	// offset so inserts/deletes between pages cannot duplicate or drop rows.
	query.cursor = server_paged || !query.skiptoken.empty();
	CompiledQuery compiled;
	try {
		SqlCompiler compiler;
		compiled = compiler.CompileCollection(query, entity, cfg.max_top, row_filter, &model);
	} catch (const ODataParseException &e) {
		return MakeError(400, "InvalidQuery", e.what());
	}

	auto result = ExecuteCompiled(con, cfg, compiled);
	if (result->HasError()) {
		return MakeError(500, "InternalError", result->GetError());
	}

	std::vector<std::string> skip_columns;
	if (!compiled.count_column.empty()) {
		skip_columns.push_back(compiled.count_column);
	}
	for (auto &column : compiled.cursor_columns) {
		skip_columns.push_back(column);
	}
	auto response = MakeJson(200, "");
	if (cfg.streaming) {
		// DataChunk -> JSON -> HTTP chunked transfer. Only a bounded chunk is
		// held in memory at a time regardless of the result set size.
		auto context_uri = EntityContextUri(cfg.base_path, entity.name, false);
		auto count_column = compiled.count_column;
		auto path = request.path;
		auto raw_query = request.raw_query;
		auto max_bytes = cfg.max_response_bytes;
		auto expands = compiled.expands;
		auto cursor_columns = compiled.cursor_columns;
		// std::function needs a copyable closure: share the result handle.
		auto shared_result = std::shared_ptr<duckdb::QueryResult>(std::move(result));
		response.stream = [shared_result, skip_columns, count_column, expands, cursor_columns, emit_count, need_count,
		                   server_paged, requested_top, current_skip, context_uri, path, raw_query,
		                   max_bytes](const HttpChunkWriter &write) {
			size_t emitted = 0;
			auto emit = [&](const std::string &fragment) {
				emitted += fragment.size();
				if (max_bytes >= 0 && static_cast<int64_t>(emitted) > max_bytes) {
					throw std::runtime_error("response exceeds odata_max_response_bytes");
				}
				write(fragment);
			};
			auto first = shared_result->Fetch();
			int64_t count = 0;
			if (need_count && first && first->size() > 0) {
				auto count_index = FindColumnIndex(*shared_result, count_column);
				if (count_index < shared_result->ColumnCount()) {
					count = first->GetValue(count_index, 0).GetValue<int64_t>();
				}
			}
			std::vector<std::string> cursor_values;
			uint64_t rows = 0;
			std::string prefix = "{\"@odata.context\":\"" + JsonEscape(context_uri) + "\"";
			if (emit_count) {
				prefix += ",\"@odata.count\":" + std::to_string(count);
			}
			prefix += ",\"value\":[";
			emit(prefix);
			if (first) {
				TrackCursor(*shared_result, *first, cursor_columns, cursor_values);
				emit(SerializeChunkRows(*first, *shared_result, rows, skip_columns, expands));
			}
			while (true) {
				auto chunk = shared_result->Fetch();
				if (!chunk) {
					break;
				}
				TrackCursor(*shared_result, *chunk, cursor_columns, cursor_values);
				emit(SerializeChunkRows(*chunk, *shared_result, rows, skip_columns, expands));
			}
			std::string suffix = "]";
			if (server_paged && requested_top >= 0 && rows == static_cast<uint64_t>(requested_top) &&
			    count > current_skip + static_cast<int64_t>(rows)) {
				auto token = EncodeCursor(cursor_values);
				suffix += ",\"@odata.nextLink\":\"" +
				          JsonEscape(NextLink(path, raw_query, current_skip + static_cast<int64_t>(rows), token)) +
				          "\"";
			}
			suffix += "}";
			emit(suffix);
		};
		return response;
	}

	// Buffered path (odata_streaming = false): same serializer, whole document.
	int64_t count = 0;
	auto first_chunk = result->Fetch();
	if (need_count && first_chunk && first_chunk->size() > 0) {
		auto count_index = FindColumnIndex(*result, compiled.count_column);
		if (count_index < result->ColumnCount()) {
			count = first_chunk->GetValue(count_index, 0).GetValue<int64_t>();
		}
	}
	uint64_t rows = 0;
	std::vector<std::string> cursor_values;
	std::string rows_json;
	if (first_chunk) {
		TrackCursor(*result, *first_chunk, compiled.cursor_columns, cursor_values);
		rows_json = SerializeChunkRows(*first_chunk, *result, rows, skip_columns, compiled.expands);
	}
	while (true) {
		auto chunk = result->Fetch();
		if (!chunk) {
			break;
		}
		TrackCursor(*result, *chunk, compiled.cursor_columns, cursor_values);
		rows_json += SerializeChunkRows(*chunk, *result, rows, skip_columns, compiled.expands);
	}
	std::string body =
	    "{\"@odata.context\":\"" + JsonEscape(EntityContextUri(cfg.base_path, entity.name, false)) + "\"";
	if (emit_count) {
		body += ",\"@odata.count\":" + std::to_string(count);
	}
	if (server_paged && requested_top >= 0 && rows == static_cast<uint64_t>(requested_top) &&
	    count > current_skip + static_cast<int64_t>(rows)) {
		auto token = EncodeCursor(cursor_values);
		body +=
		    ",\"@odata.nextLink\":\"" +
		    JsonEscape(NextLink(request.path, request.raw_query, current_skip + static_cast<int64_t>(rows), token)) +
		    "\"";
	}
	body += ",\"value\":[" + rows_json + "]}";
	if (cfg.max_response_bytes >= 0 && static_cast<int64_t>(body.size()) > cfg.max_response_bytes) {
		return MakeError(413, "ResponseTooLarge", "response exceeds odata_max_response_bytes");
	}
	response.body = std::move(body);
	return response;
}

} // namespace duckdb_odata
