//===----------------------------------------------------------------------===//
// odata / auth
//
// Pluggable authentication (Bearer / API Key / Basic / JWT HS256). Authentication
// produces an AuthIdentity; authorization and row-level security consume it
// before any OData parsing or SQL compilation happens (design doc 2.7.1).
//===----------------------------------------------------------------------===//
#pragma once

#include <string>
#include <vector>

namespace duckdb_odata {

struct HttpRequest;

enum class AuthScheme { BEARER, API_KEY, BASIC, JWT };

std::string AuthSchemeName(AuthScheme scheme);
bool ParseAuthScheme(const std::string &name, AuthScheme &scheme);

struct AuthConfig {
	AuthScheme scheme = AuthScheme::BEARER;
	// Shared secret for Bearer / API Key / Basic-password fallbacks.
	std::string token;
	// HS256 shared secret for the JWT scheme.
	std::string jwt_secret;
};

// A registered credential maps a presented secret to an OData principal and,
// optionally, to the tenant used by row-level security policies.
struct AuthCredential {
	std::string user;
	std::string secret;
	std::string tenant;
};

struct AuthIdentity {
	bool authenticated = false;
	std::string user;
	std::string tenant;
	std::vector<std::string> roles;
};

// Validate request credentials and return the resolved identity. When no
// authentication is configured (empty token/secret and no credentials), an
// anonymous identity is returned so embedded v0.1 deployments keep working.
AuthIdentity AuthenticateRequest(const HttpRequest &request, const AuthConfig &config,
                                 const std::vector<AuthCredential> &credentials);

bool CheckBearerToken(const std::string &authorization_header, const std::string &expected_token);
std::string GenerateAuthToken();

} // namespace duckdb_odata
