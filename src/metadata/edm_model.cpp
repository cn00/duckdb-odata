#include "metadata/edm_model.hpp"

#include "common/string_util.hpp"
#include "parser/errors.hpp"

namespace duckdb_odata {

EdmType DuckDBTypeToEdm(const std::string &duckdb_type, bool &serializable) {
	serializable = true;
	auto full = Trim(ToLower(duckdb_type));
	auto t = full;
	// Strip any parameters like DECIMAL(18,3), VARCHAR(10), TIME(3)
	auto paren = t.find('(');
	if (paren != std::string::npos) {
		t = t.substr(0, paren);
	}
	t = Trim(t);

	if (t == "boolean" || t == "bool") {
		return EdmType::BOOLEAN;
	}
	if (t == "tinyint" || t == "int1") {
		return EdmType::SBYTE;
	}
	if (t == "smallint" || t == "int2") {
		return EdmType::INT16;
	}
	if (t == "integer" || t == "int4" || t == "int" || t == "signed") {
		return EdmType::INT32;
	}
	if (t == "bigint" || t == "int8" || t == "long") {
		return EdmType::INT64;
	}
	if (t == "hugeint") {
		return EdmType::DECIMAL; // precision beyond Int64; Edm.Decimal is closest
	}
	if (t == "utinyint" || t == "usmallint" || t == "uinteger" || t == "ubigint" || t == "uhugeint") {
		serializable = true;
		return EdmType::DECIMAL;
	}
	if (t == "float" || t == "real") {
		return EdmType::SINGLE;
	}
	if (t == "double") {
		return EdmType::DOUBLE;
	}
	if (t == "decimal" || t == "numeric" || t == "money") {
		return EdmType::DECIMAL;
	}
	if (t == "varchar" || t == "char" || t == "bpchar" || t == "text" || t == "string") {
		return EdmType::STRING;
	}
	if (t == "date") {
		return EdmType::DATE;
	}
	if (t == "time" || t == "timetz") {
		return EdmType::TIME_OF_DAY;
	}
	if (t == "timestamp" || t == "timestamp with time zone" || t == "timestamptz" || t == "datetime" ||
	    t == "datetime2") {
		return EdmType::DATETIME_OFFSET;
	}
	if (t == "uuid") {
		return EdmType::GUID;
	}
	if (t == "blob" || t == "bytea" || t == "binary" || t == "varbinary" || t == "bit" || t == "bitstring") {
		return EdmType::BINARY;
	}
	// v0.3 richer types. DuckDB reports arrays as `TYPE[N]` and lists as
	// `TYPE[]`; STRUCT/MAP/UNION are reported with their full type signature.
	if (t == "json") {
		return EdmType::JSON;
	}
	if (t == "interval") {
		return EdmType::INTERVAL;
	}
	if (t == "geometry" || t == "geography" || t == "wkb_blob") {
		return EdmType::GEOMETRY;
	}
	if (!t.empty() && t.back() == ']') {
		auto open = t.find('[');
		if (open != std::string::npos) {
			auto size_text = t.substr(open + 1, t.size() - open - 2);
			bool is_array = !size_text.empty();
			for (char c : size_text) {
				if (c < '0' || c > '9') {
					is_array = false;
					break;
				}
			}
			return is_array ? EdmType::ARRAY : EdmType::LIST;
		}
	}
	if (full.rfind("struct(", 0) == 0) {
		return EdmType::STRUCT;
	}
	if (full.rfind("map(", 0) == 0) {
		return EdmType::MAP;
	}
	if (full.rfind("union(", 0) == 0) {
		return EdmType::UNION;
	}
	serializable = false;
	return EdmType::UNSUPPORTED;
}

const char *EdmTypeName(EdmType type) {
	switch (type) {
	case EdmType::BOOLEAN:
		return "Edm.Boolean";
	case EdmType::SBYTE:
		return "Edm.SByte";
	case EdmType::INT16:
		return "Edm.Int16";
	case EdmType::INT32:
		return "Edm.Int32";
	case EdmType::INT64:
		return "Edm.Int64";
	case EdmType::SINGLE:
		return "Edm.Single";
	case EdmType::DOUBLE:
		return "Edm.Double";
	case EdmType::DECIMAL:
		return "Edm.Decimal";
	case EdmType::STRING:
		return "Edm.String";
	case EdmType::DATE:
		return "Edm.Date";
	case EdmType::TIME_OF_DAY:
		return "Edm.TimeOfDay";
	case EdmType::DATETIME_OFFSET:
		return "Edm.DateTimeOffset";
	case EdmType::GUID:
		return "Edm.Guid";
	case EdmType::BINARY:
		return "Edm.Binary";
	case EdmType::LIST:
	case EdmType::ARRAY:
		return "Collection(Edm.String)";
	case EdmType::INTERVAL:
		return "Edm.Duration";
	case EdmType::STRUCT:
	case EdmType::MAP:
	case EdmType::UNION:
	case EdmType::JSON:
	case EdmType::GEOMETRY:
		return "Edm.String";
	default:
		return "Edm.String";
	}
}

bool IsSupportedEdmType(EdmType type) {
	return type != EdmType::UNSUPPORTED;
}

bool IsComplexEdmType(EdmType type) {
	switch (type) {
	case EdmType::LIST:
	case EdmType::ARRAY:
	case EdmType::STRUCT:
	case EdmType::MAP:
	case EdmType::UNION:
	case EdmType::JSON:
	case EdmType::INTERVAL:
	case EdmType::GEOMETRY:
		return true;
	default:
		return false;
	}
}

NavigationCardinality ParseNavigationCardinality(const std::string &text) {
	auto lower = ToLower(text);
	if (lower == "many-to-one" || lower == "many_to_one" || lower == "manytoone") {
		return NavigationCardinality::MANY_TO_ONE;
	}
	if (lower == "one-to-many" || lower == "one_to_many" || lower == "onetomany") {
		return NavigationCardinality::ONE_TO_MANY;
	}
	throw ODataParseException("invalid navigation cardinality '" + text + "' (expected many-to-one or one-to-many)");
}

std::string XmlEscape(const std::string &s) {
	std::string out;
	for (char c : s) {
		switch (c) {
		case '&':
			out += "&amp;";
			break;
		case '<':
			out += "&lt;";
			break;
		case '>':
			out += "&gt;";
			break;
		case '"':
			out += "&quot;";
			break;
		case '\'':
			out += "&apos;";
			break;
		default:
			out += c;
		}
	}
	return out;
}

std::string GenerateEdmx(const EdmModel &model) {
	std::string xml;
	xml += "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n";
	xml += "<edmx:Edmx Version=\"4.0\" xmlns:edmx=\"http://docs.oasis-open.org/odata/ns/edmx\">\n";
	xml += "  <edmx:DataServices>\n";
	xml += "    <Schema Namespace=\"DuckDB\" xmlns=\"http://docs.oasis-open.org/odata/ns/edm\">\n";

	for (auto &entity : model.entities) {
		// EntityType
		xml += "      <EntityType Name=\"" + XmlEscape(entity.name) + "\">\n";
		if (entity.has_key) {
			xml += "        <Key>\n";
			for (auto &prop : entity.properties) {
				if (prop.is_key) {
					xml += "          <PropertyRef Name=\"" + XmlEscape(prop.name) + "\"/>\n";
				}
			}
			xml += "        </Key>\n";
		}
		for (auto &prop : entity.properties) {
			if (!prop.serializable) {
				continue; // complex types not modelled in v0.1
			}
			xml += "        <Property Name=\"" + XmlEscape(prop.name) + "\" Type=\"" +
			       std::string(EdmTypeName(prop.edm_type)) + "\"";
			if (!prop.nullable) {
				xml += " Nullable=\"false\"";
			}
			xml += "/>\n";
		}
		for (auto &nav : entity.navigations) {
			xml += "        <NavigationProperty Name=\"" + XmlEscape(nav.name) + "\" Type=\"";
			if (nav.cardinality == NavigationCardinality::ONE_TO_MANY) {
				xml += "Collection(DuckDB." + XmlEscape(nav.target) + ")";
			} else {
				xml += "DuckDB." + XmlEscape(nav.target);
			}
			xml += "\"/>\n";
		}
		xml += "      </EntityType>\n";
	}
	// container
	xml += "      <EntityContainer Name=\"DuckDBContext\">\n";
	for (auto &entity : model.entities) {
		xml += "        <EntitySet Name=\"" + XmlEscape(entity.name) + "\" EntityType=\"DuckDB." +
		       XmlEscape(entity.name) + "\"/>\n";
	}
	xml += "      </EntityContainer>\n";
	xml += "    </Schema>\n";
	xml += "  </edmx:DataServices>\n";
	xml += "</edmx:Edmx>\n";
	return xml;
}

} // namespace duckdb_odata
