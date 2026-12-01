//===----------------------------------------------------------------------===//
// odata / metadata / edm model
//
// EDM (Entity Data Model) description of an exposed entity set: the columns
// of a DuckDB table mapped onto OData types (design doc sections 13-14).
//===----------------------------------------------------------------------===//
#pragma once

#include <string>
#include <vector>

namespace duckdb_odata {

// OData primitive types used by v0.1 (design doc section 14 mapping table).
enum class EdmType {
	BOOLEAN,         // Edm.Boolean
	SBYTE,           // Edm.SByte
	INT16,           // Edm.Int16
	INT32,           // Edm.Int32
	INT64,           // Edm.Int64
	SINGLE,          // Edm.Single
	DOUBLE,          // Edm.Double
	DECIMAL,         // Edm.Decimal
	STRING,          // Edm.String
	DATE,            // Edm.Date
	TIME_OF_DAY,     // Edm.TimeOfDay
	DATETIME_OFFSET, // Edm.DateTimeOffset
	GUID,            // Edm.Guid
	BINARY,          // Edm.Binary
	LIST,            // DuckDB LIST
	ARRAY,           // DuckDB ARRAY
	STRUCT,          // DuckDB STRUCT
	MAP,             // DuckDB MAP
	UNION,           // DuckDB UNION
	JSON,            // DuckDB JSON (VARCHAR alias)
	INTERVAL,        // DuckDB INTERVAL (Edm.Duration)
	GEOMETRY,        // DuckDB GEOMETRY (WKB string fallback)
	UNSUPPORTED
};

// v0.3 relationship metadata (design doc section 15 / Milestone 7).
enum class NavigationCardinality { MANY_TO_ONE, ONE_TO_MANY };

struct EdmNavigationProperty {
	std::string name;                      // navigation property name, e.g. "customer"
	std::string target;                    // public entity-set name of the target entity
	std::vector<std::string> from_columns; // columns on this entity
	std::vector<std::string> to_columns;   // matching columns on the target
	NavigationCardinality cardinality = NavigationCardinality::MANY_TO_ONE;
};

struct EdmProperty {
	std::string name;
	EdmType edm_type = EdmType::STRING;
	bool nullable = true;
	bool is_key = false;
	// DuckDB-side type name (as reported by duckdb_columns()), e.g. "BIGINT",
	// used to emit typed SQL casts and JSON serialization hints.
	std::string duckdb_type;
	// Whether duckdb_type is a scalar type we can safely project/serialize.
	bool serializable = true;
};

// An exposed entity set. `name` is the public OData name, `catalog/schema/table`
// identify the DuckDB object (empty catalog => current).
struct EdmEntity {
	std::string name;
	std::string catalog;
	std::string schema;
	std::string table;
	std::vector<EdmProperty> properties;
	std::vector<EdmNavigationProperty> navigations;
	bool has_key = false;
};

// Whole EDM: list of exposed entities, in $metadata order.
struct EdmModel {
	std::vector<EdmEntity> entities;
};

// Map a DuckDB type name (string, as reported by the DuckDB catalog) to an
// EDM type. Complex / not-yet-supported types map to UNSUPPORTED.
EdmType DuckDBTypeToEdm(const std::string &duckdb_type, bool &serializable);

// Pretty EDM type name used in EDMX documents (e.g. "Edm.Int64").
const char *EdmTypeName(EdmType type);

// Is the given type a "supported scalar" for v0.1 projection/serialization?
bool IsSupportedEdmType(EdmType type);

// v0.3: complex types are serializable but have no dedicated OData primitive.
bool IsComplexEdmType(EdmType type);

// Parse "many-to-one" / "one-to-many" (case-insensitive). Throws
// ODataParseException for other values.
NavigationCardinality ParseNavigationCardinality(const std::string &text);

// Render an EDMX (CSDL XML) document for the model (design doc section 13).
std::string GenerateEdmx(const EdmModel &model);

} // namespace duckdb_odata
