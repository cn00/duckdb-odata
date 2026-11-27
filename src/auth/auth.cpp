#include "auth/auth.hpp"

#include "common/string_util.hpp"
#include "server/http_request.hpp"

#include <cctype>
#include <ctime>
#include <random>

namespace duckdb_odata {

namespace {

bool ConstantTimeEquals(const std::string &a, const std::string &b) {
	if (a.size() != b.size()) {
		return false;
	}
	unsigned char diff = 0;
	for (size_t i = 0; i < a.size(); i++) {
		diff |= static_cast<unsigned char>(a[i] ^ b[i]);
	}
	return diff == 0;
}

// Self-contained SHA-256/HMAC-SHA256 for JWT HS256 verification. DuckDB's base
// EncryptionUtil does not implement HMAC in every build, so we do not depend
// on an external crypto library here.
struct Sha256 {
	uint32_t state[8] = {0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
	                     0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U};
	unsigned char buffer[64] = {};
	size_t buffered = 0;
	uint64_t total = 0;

	static uint32_t Rotate(uint32_t x, int n) {
		return (x >> n) | (x << (32 - n));
	}

	void Block(const unsigned char *p) {
		static const uint32_t k[64] = {
		    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
		    0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
		    0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
		    0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
		    0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
		    0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
		    0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
		    0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U};
		uint32_t w[64];
		for (size_t i = 0; i < 16; i++) {
			const size_t offset = i * 4;
			w[i] = (uint32_t(p[offset]) << 24) | (uint32_t(p[offset + 1]) << 16) | (uint32_t(p[offset + 2]) << 8) |
			       uint32_t(p[offset + 3]);
		}
		for (int i = 16; i < 64; i++) {
			auto s0 = Rotate(w[i - 15], 7) ^ Rotate(w[i - 15], 18) ^ (w[i - 15] >> 3);
			auto s1 = Rotate(w[i - 2], 17) ^ Rotate(w[i - 2], 19) ^ (w[i - 2] >> 10);
			w[i] = w[i - 16] + s0 + w[i - 7] + s1;
		}
		auto a = state[0];
		auto b = state[1];
		auto c = state[2];
		auto d = state[3];
		auto e = state[4];
		auto f = state[5];
		auto g = state[6];
		auto h = state[7];
		for (int i = 0; i < 64; i++) {
			auto s1 = Rotate(e, 6) ^ Rotate(e, 11) ^ Rotate(e, 25);
			auto ch = (e & f) ^ ((~e) & g);
			auto temp1 = h + s1 + ch + k[i] + w[i];
			auto s0 = Rotate(a, 2) ^ Rotate(a, 13) ^ Rotate(a, 22);
			auto maj = (a & b) ^ (a & c) ^ (b & c);
			auto temp2 = s0 + maj;
			h = g;
			g = f;
			f = e;
			e = d + temp1;
			d = c;
			c = b;
			b = a;
			a = temp1 + temp2;
		}
		state[0] += a;
		state[1] += b;
		state[2] += c;
		state[3] += d;
		state[4] += e;
		state[5] += f;
		state[6] += g;
		state[7] += h;
	}

	void Update(const std::string &input) {
		total += input.size();
		for (char c : input) {
			buffer[buffered++] = static_cast<unsigned char>(c);
			if (buffered == 64) {
				Block(buffer);
				buffered = 0;
			}
		}
	}

	void Finish(unsigned char out[32]) {
		auto bit_length = total * 8;
		// Pad to 56 mod 64, then append the big-endian bit length.
		if (buffered < 56) {
			unsigned char block[64] = {};
			for (size_t i = 0; i < buffered; i++) {
				block[i] = buffer[i];
			}
			block[buffered] = 0x80;
			for (size_t i = 0; i < 8; i++) {
				block[56 + i] = static_cast<unsigned char>(bit_length >> (56 - i * 8));
			}
			Block(block);
		} else {
			unsigned char first[64] = {};
			for (size_t i = 0; i < buffered; i++) {
				first[i] = buffer[i];
			}
			first[buffered] = 0x80;
			Block(first);
			unsigned char second[64] = {};
			for (size_t i = 0; i < 8; i++) {
				second[56 + i] = static_cast<unsigned char>(bit_length >> (56 - i * 8));
			}
			Block(second);
		}
		for (size_t i = 0; i < 8; i++) {
			const size_t offset = i * 4;
			out[offset] = static_cast<unsigned char>(state[i] >> 24);
			out[offset + 1] = static_cast<unsigned char>(state[i] >> 16);
			out[offset + 2] = static_cast<unsigned char>(state[i] >> 8);
			out[offset + 3] = static_cast<unsigned char>(state[i]);
		}
	}
};

void HmacSha256(const std::string &key_text, const std::string &message, unsigned char out[32]) {
	std::string key = key_text;
	if (key.size() > 64) {
		auto digest = Sha256();
		digest.Update(key);
		unsigned char hashed[32];
		digest.Finish(hashed);
		key.assign(reinterpret_cast<const char *>(hashed), 32);
	}
	unsigned char ipad[64];
	unsigned char opad[64];
	for (int i = 0; i < 64; i++) {
		auto k = i < static_cast<int>(key.size()) ? static_cast<unsigned char>(key[i]) : 0;
		ipad[i] = static_cast<unsigned char>(k ^ 0x36);
		opad[i] = static_cast<unsigned char>(k ^ 0x5c);
	}
	std::string inner(reinterpret_cast<const char *>(ipad), 64);
	inner += message;
	auto inner_hash = Sha256();
	inner_hash.Update(inner);
	unsigned char inner_digest[32];
	inner_hash.Finish(inner_digest);
	std::string outer(reinterpret_cast<const char *>(opad), 64);
	outer.append(reinterpret_cast<const char *>(inner_digest), 32);
	auto outer_hash = Sha256();
	outer_hash.Update(outer);
	outer_hash.Finish(out);
}

int Base64Value(char c) {
	if (c >= 'A' && c <= 'Z') {
		return c - 'A';
	}
	if (c >= 'a' && c <= 'z') {
		return c - 'a' + 26;
	}
	if (c >= '0' && c <= '9') {
		return c - '0' + 52;
	}
	if (c == '+' || c == '-') {
		return 62;
	}
	if (c == '/' || c == '_') {
		return 63;
	}
	return -1;
}

std::string Base64Decode(const std::string &input, bool url_safe) {
	std::string out;
	int acc = 0;
	int bits = 0;
	for (char c : input) {
		if (c == '=' || c == '\r' || c == '\n') {
			continue;
		}
		(void)url_safe;
		int v = Base64Value(c);
		if (v < 0) {
			return "";
		}
		acc = (acc << 6) | v;
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			out += static_cast<char>((acc >> bits) & 0xFF);
		}
	}
	return out;
}

bool ParseJsonString(const std::string &json, size_t &pos, std::string &out) {
	if (pos >= json.size() || json[pos] != '"') {
		return false;
	}
	pos++;
	out.clear();
	while (pos < json.size()) {
		char c = json[pos++];
		if (c == '"') {
			return true;
		}
		if (c == '\\') {
			if (pos >= json.size()) {
				return false;
			}
			char e = json[pos++];
			switch (e) {
			case 'n':
				out += '\n';
				break;
			case 'r':
				out += '\r';
				break;
			case 't':
				out += '\t';
				break;
			default:
				out += e;
				break;
			}
		} else {
			out += c;
		}
	}
	return false;
}

// Minimal flat-object reader for JWT claims. Nested objects are skipped as raw
// values; only the scalar claims we use (sub/tenant/exp/roles) are decoded.
bool FindJsonMember(const std::string &json, const std::string &key, std::string &value) {
	size_t pos = json.find('{');
	if (pos == std::string::npos) {
		return false;
	}
	pos++;
	while (pos < json.size()) {
		while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) {
			pos++;
		}
		if (pos < json.size() && json[pos] == '}') {
			return false;
		}
		std::string member;
		if (!ParseJsonString(json, pos, member)) {
			return false;
		}
		while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) {
			pos++;
		}
		if (pos >= json.size() || json[pos] != ':') {
			return false;
		}
		pos++;
		while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) {
			pos++;
		}
		size_t begin = pos;
		if (pos < json.size() && json[pos] == '"') {
			std::string ignored;
			if (!ParseJsonString(json, pos, ignored)) {
				return false;
			}
		} else if (pos < json.size() && json[pos] == '[') {
			int depth = 0;
			while (pos < json.size()) {
				if (json[pos] == '[') {
					depth++;
				} else if (json[pos] == ']') {
					depth--;
					if (depth == 0) {
						pos++;
						break;
					}
				} else if (json[pos] == '"') {
					std::string ignored;
					if (!ParseJsonString(json, pos, ignored)) {
						return false;
					}
					continue;
				}
				pos++;
			}
		} else {
			while (pos < json.size() && json[pos] != ',' && json[pos] != '}') {
				pos++;
			}
		}
		if (member == key) {
			value = Trim(json.substr(begin, pos - begin));
			return true;
		}
		while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) {
			pos++;
		}
		if (pos < json.size() && json[pos] == ',') {
			pos++;
		} else {
			return false;
		}
	}
	return false;
}

std::string JsonStringValue(const std::string &raw) {
	std::string result;
	size_t pos = 0;
	if (!ParseJsonString(raw, pos, result)) {
		return "";
	}
	return result;
}

std::vector<std::string> JsonStringArray(const std::string &raw) {
	std::vector<std::string> result;
	size_t pos = raw.find('[');
	if (pos == std::string::npos) {
		return result;
	}
	pos++;
	while (pos < raw.size()) {
		while (pos < raw.size() && (raw[pos] == ',' || std::isspace(static_cast<unsigned char>(raw[pos])))) {
			pos++;
		}
		if (pos >= raw.size() || raw[pos] == ']') {
			break;
		}
		std::string item;
		if (!ParseJsonString(raw, pos, item)) {
			break;
		}
		result.push_back(item);
	}
	return result;
}

// Verify an HS256 compact JWS without pulling in a JOSE library: HMAC is
// delegated to DuckDB's EncryptionUtil (OpenSSL when available).
bool VerifyJwtHs256(const std::string &token, const std::string &secret, std::string &payload) {
	if (secret.empty()) {
		return false;
	}
	size_t first = token.find('.');
	size_t second = first == std::string::npos ? std::string::npos : token.find('.', first + 1);
	if (first == std::string::npos || second == std::string::npos || token.find('.', second + 1) != std::string::npos) {
		return false;
	}
	auto header = Base64Decode(token.substr(0, first), true);
	if (header.find("\"alg\":\"HS256\"") == std::string::npos) {
		return false;
	}
	auto signing_input = token.substr(0, second);
	auto signature = Base64Decode(token.substr(second + 1), true);
	unsigned char digest[32];
	HmacSha256(secret, signing_input, digest);
	if (signature.size() != sizeof(digest)) {
		return false;
	}
	unsigned char diff = 0;
	for (size_t i = 0; i < sizeof(digest); i++) {
		diff |= static_cast<unsigned char>(digest[i] ^ static_cast<unsigned char>(signature[i]));
	}
	if (diff != 0) {
		return false;
	}
	payload = Base64Decode(token.substr(first + 1, second - first - 1), true);
	return !payload.empty();
}

bool ClaimsFromJwt(const std::string &token, const std::string &secret, AuthIdentity &identity) {
	std::string payload;
	if (!VerifyJwtHs256(token, secret, payload)) {
		return false;
	}
	std::string raw;
	if (FindJsonMember(payload, "sub", raw)) {
		identity.user = JsonStringValue(raw);
	}
	raw.clear();
	if (FindJsonMember(payload, "tenant", raw) || FindJsonMember(payload, "tenant_id", raw)) {
		identity.tenant = JsonStringValue(raw);
	}
	raw.clear();
	if (FindJsonMember(payload, "roles", raw)) {
		identity.roles = JsonStringArray(raw);
	}
	raw.clear();
	if (FindJsonMember(payload, "exp", raw)) {
		try {
			auto expires = std::stoll(raw);
			if (expires <= static_cast<int64_t>(std::time(nullptr))) {
				return false;
			}
		} catch (...) {
			return false;
		}
	}
	identity.authenticated = true;
	return true;
}

const AuthCredential *FindCredential(const std::vector<AuthCredential> &credentials, const std::string &secret,
                                     const std::string &user = "") {
	for (auto &credential : credentials) {
		if (!ConstantTimeEquals(credential.secret, secret)) {
			continue;
		}
		if (!user.empty() && ToLower(credential.user) != ToLower(user)) {
			continue;
		}
		return &credential;
	}
	return nullptr;
}

} // namespace

std::string AuthSchemeName(AuthScheme scheme) {
	switch (scheme) {
	case AuthScheme::API_KEY:
		return "api_key";
	case AuthScheme::BASIC:
		return "basic";
	case AuthScheme::JWT:
		return "jwt";
	case AuthScheme::BEARER:
		break;
	}
	return "bearer";
}

bool ParseAuthScheme(const std::string &name, AuthScheme &scheme) {
	auto lower = ToLower(Trim(name));
	if (lower == "bearer" || lower == "token") {
		scheme = AuthScheme::BEARER;
	} else if (lower == "api_key" || lower == "apikey") {
		scheme = AuthScheme::API_KEY;
	} else if (lower == "basic") {
		scheme = AuthScheme::BASIC;
	} else if (lower == "jwt") {
		scheme = AuthScheme::JWT;
	} else {
		return false;
	}
	return true;
}

bool CheckBearerToken(const std::string &authorization_header, const std::string &expected_token) {
	HttpRequest request;
	request.headers["authorization"] = authorization_header;
	AuthConfig config;
	config.scheme = AuthScheme::BEARER;
	config.token = expected_token;
	return AuthenticateRequest(request, config, {}).authenticated;
}

std::string GenerateAuthToken() {
	static const char *hex = "0123456789ABCDEF";
	std::random_device rd;
	std::uniform_int_distribution<int> byte(0, 255);
	std::string token;
	token.reserve(32);
	for (int i = 0; i < 16; i++) {
		int b = byte(rd);
		token += hex[(b >> 4) & 0xF];
		token += hex[b & 0xF];
	}
	return token;
}

AuthIdentity AuthenticateRequest(const HttpRequest &request, const AuthConfig &config,
                                 const std::vector<AuthCredential> &credentials) {
	AuthIdentity identity;
	// Embedded deployments may disable auth entirely (v0.1 behavior).
	if (config.token.empty() && config.jwt_secret.empty() && credentials.empty()) {
		identity.authenticated = true;
		return identity;
	}
	auto authorization = request.GetHeader("Authorization");
	auto scheme_sep = authorization.find(' ');
	auto scheme = scheme_sep == std::string::npos ? authorization : authorization.substr(0, scheme_sep);
	auto presented = scheme_sep == std::string::npos ? "" : Trim(authorization.substr(scheme_sep + 1));

	switch (config.scheme) {
	case AuthScheme::JWT: {
		if (ToLower(scheme) == "bearer" && ClaimsFromJwt(presented, config.jwt_secret, identity)) {
			return identity;
		}
		return identity;
	}
	case AuthScheme::API_KEY: {
		auto api_key = request.GetHeader("X-API-Key");
		if (api_key.empty() && ToLower(scheme) == "apikey") {
			api_key = presented;
		}
		if (api_key.empty()) {
			return identity;
		}
		auto *credential = FindCredential(credentials, api_key);
		if (credential) {
			identity.authenticated = true;
			identity.user = credential->user;
			identity.tenant = credential->tenant;
			return identity;
		}
		if (!config.token.empty() && ConstantTimeEquals(api_key, config.token)) {
			identity.authenticated = true;
			identity.user = "api-key";
			return identity;
		}
		return identity;
	}
	case AuthScheme::BASIC: {
		if (ToLower(scheme) != "basic") {
			return identity;
		}
		auto decoded = Base64Decode(presented, false);
		auto colon = decoded.find(':');
		if (colon == std::string::npos) {
			return identity;
		}
		auto user = decoded.substr(0, colon);
		auto password = decoded.substr(colon + 1);
		auto *credential = FindCredential(credentials, password, user);
		if (credential) {
			identity.authenticated = true;
			identity.user = credential->user;
			identity.tenant = credential->tenant;
			return identity;
		}
		if (!config.token.empty() && ConstantTimeEquals(password, config.token)) {
			identity.authenticated = true;
			identity.user = user;
			return identity;
		}
		return identity;
	}
	case AuthScheme::BEARER: {
		if (ToLower(scheme) != "bearer" || presented.empty()) {
			return identity;
		}
		auto *credential = FindCredential(credentials, presented);
		if (credential) {
			identity.authenticated = true;
			identity.user = credential->user;
			identity.tenant = credential->tenant;
			return identity;
		}
		if (!config.token.empty() && ConstantTimeEquals(presented, config.token)) {
			identity.authenticated = true;
			identity.user = "bearer";
			return identity;
		}
		return identity;
	}
	}
	return identity;
}

} // namespace duckdb_odata
