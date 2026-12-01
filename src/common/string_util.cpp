#include "common/string_util.hpp"

#include <cctype>

namespace duckdb_odata {

std::string QuoteIdentifier(const std::string &name) {
	std::string result = "\"";
	for (auto c : name) {
		if (c == '"') {
			result += "\"\"";
		} else {
			result += c;
		}
	}
	result += "\"";
	return result;
}

std::string QuoteStringLiteral(const std::string &value) {
	std::string result = "'";
	for (auto c : value) {
		if (c == '\'') {
			result += "''";
		} else {
			result += c;
		}
	}
	result += "'";
	return result;
}

std::string JsonEscape(const std::string &value) {
	std::string result;
	result.reserve(value.size() + 8);
	for (unsigned char c : value) {
		switch (c) {
		case '"':
			result += "\\\"";
			break;
		case '\\':
			result += "\\\\";
			break;
		case '\b':
			result += "\\b";
			break;
		case '\f':
			result += "\\f";
			break;
		case '\n':
			result += "\\n";
			break;
		case '\r':
			result += "\\r";
			break;
		case '\t':
			result += "\\t";
			break;
		default:
			if (c < 0x20) {
				char buf[8];
				snprintf(buf, sizeof(buf), "\\u%04x", c);
				result += buf;
			} else {
				result += static_cast<char>(c);
			}
		}
	}
	return result;
}

static int HexValue(char c) {
	if (c >= '0' && c <= '9') {
		return c - '0';
	}
	if (c >= 'a' && c <= 'f') {
		return c - 'a' + 10;
	}
	if (c >= 'A' && c <= 'F') {
		return c - 'A' + 10;
	}
	return -1;
}

std::string UrlDecode(const std::string &input) {
	std::string result;
	result.reserve(input.size());
	for (size_t i = 0; i < input.size(); i++) {
		char c = input[i];
		if (c == '%' && i + 2 < input.size()) {
			int hi = HexValue(input[i + 1]);
			int lo = HexValue(input[i + 2]);
			if (hi >= 0 && lo >= 0) {
				result += static_cast<char>((hi << 4) | lo);
				i += 2;
				continue;
			}
		} else if (c == '+') {
			result += ' ';
			continue;
		}
		result += c;
	}
	return result;
}

std::string UrlEncode(const std::string &input) {
	static const char *hex = "0123456789ABCDEF";
	std::string result;
	result.reserve(input.size());
	for (unsigned char c : input) {
		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
		    c == '.' || c == '~' || c == '$') {
			result += static_cast<char>(c);
		} else {
			result += '%';
			result += hex[(c >> 4) & 15];
			result += hex[c & 15];
		}
	}
	return result;
}

std::vector<std::pair<std::string, std::string>> ParseQueryString(const std::string &query) {
	std::vector<std::pair<std::string, std::string>> result;
	if (query.empty()) {
		return result;
	}
	size_t pos = 0;
	while (pos <= query.size()) {
		size_t amp = query.find('&', pos);
		std::string pair = query.substr(pos, amp == std::string::npos ? std::string::npos : amp - pos);
		if (!pair.empty()) {
			size_t eq = pair.find('=');
			if (eq == std::string::npos) {
				result.emplace_back(UrlDecode(pair), "");
			} else {
				result.emplace_back(UrlDecode(pair.substr(0, eq)), UrlDecode(pair.substr(eq + 1)));
			}
		}
		if (amp == std::string::npos) {
			break;
		}
		pos = amp + 1;
	}
	return result;
}

std::string ToLower(const std::string &input) {
	std::string result = input;
	for (auto &c : result) {
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	}
	return result;
}

std::string Trim(const std::string &input) {
	size_t start = 0;
	while (start < input.size() && std::isspace(static_cast<unsigned char>(input[start]))) {
		start++;
	}
	size_t end = input.size();
	while (end > start && std::isspace(static_cast<unsigned char>(input[end - 1]))) {
		end--;
	}
	return input.substr(start, end - start);
}

bool StartsWith(const std::string &name, const std::string &prefix) {
	return name.size() >= prefix.size() && name.compare(0, prefix.size(), prefix) == 0;
}

std::vector<std::string> SplitTopLevel(const std::string &input, char delimiter) {
	std::vector<std::string> result;
	if (input.empty()) {
		return result;
	}
	size_t start = 0;
	int depth = 0;
	bool quoted = false;
	for (size_t i = 0; i < input.size(); i++) {
		char c = input[i];
		if (c == '\'') {
			if (quoted && i + 1 < input.size() && input[i + 1] == '\'') {
				i++;
			} else {
				quoted = !quoted;
			}
		} else if (!quoted && c == '(') {
			depth++;
		} else if (!quoted && c == ')') {
			depth--;
		} else if (!quoted && depth == 0 && c == delimiter) {
			result.push_back(Trim(input.substr(start, i - start)));
			start = i + 1;
		}
	}
	result.push_back(Trim(input.substr(start)));
	return result;
}

namespace {

std::string Base64UrlEncode(const std::string &input) {
	static const char *table = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
	std::string out;
	size_t i = 0;
	while (i + 3 <= input.size()) {
		unsigned n = (static_cast<unsigned char>(input[i]) << 16) | (static_cast<unsigned char>(input[i + 1]) << 8) |
		             static_cast<unsigned char>(input[i + 2]);
		out += table[(n >> 18) & 63];
		out += table[(n >> 12) & 63];
		out += table[(n >> 6) & 63];
		out += table[n & 63];
		i += 3;
	}
	size_t remaining = input.size() - i;
	if (remaining == 1) {
		unsigned n = static_cast<unsigned char>(input[i]) << 16;
		out += table[(n >> 18) & 63];
		out += table[(n >> 12) & 63];
	} else if (remaining == 2) {
		unsigned n = (static_cast<unsigned char>(input[i]) << 16) | (static_cast<unsigned char>(input[i + 1]) << 8);
		out += table[(n >> 18) & 63];
		out += table[(n >> 12) & 63];
		out += table[(n >> 6) & 63];
	}
	return out;
}

std::string Base64UrlDecode(const std::string &input) {
	std::string padded = input;
	for (auto &c : padded) {
		if (c == '-') {
			c = '+';
		} else if (c == '_') {
			c = '/';
		}
	}
	while (padded.size() % 4 != 0) {
		padded += '=';
	}
	std::string out;
	unsigned accum = 0;
	int bits = 0;
	for (char c : padded) {
		if (c == '=') {
			break;
		}
		int value = -1;
		if (c >= 'A' && c <= 'Z') {
			value = c - 'A';
		} else if (c >= 'a' && c <= 'z') {
			value = c - 'a' + 26;
		} else if (c >= '0' && c <= '9') {
			value = c - '0' + 52;
		} else if (c == '+') {
			value = 62;
		} else if (c == '/') {
			value = 63;
		}
		if (value < 0) {
			return "";
		}
		accum = (accum << 6) | static_cast<unsigned>(value);
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			out += static_cast<char>((accum >> bits) & 0xff);
		}
	}
	return out;
}

} // namespace

std::string EncodeCursor(const std::vector<std::string> &values) {
	std::string plain = "v1";
	for (auto &value : values) {
		plain += '\x1f';
		plain += value;
	}
	return Base64UrlEncode(plain);
}

std::vector<std::string> DecodeCursor(const std::string &token) {
	std::vector<std::string> result;
	if (token.empty()) {
		return result;
	}
	auto plain = Base64UrlDecode(token);
	auto parts = SplitTopLevel(plain, '\x1f');
	if (parts.empty() || parts[0] != "v1") {
		return {};
	}
	result.assign(parts.begin() + 1, parts.end());
	return result;
}

} // namespace duckdb_odata
