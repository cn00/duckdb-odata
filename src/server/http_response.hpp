//===----------------------------------------------------------------------===//
// odata / server / http response
//
// HTTP/1.1 response model. Buffered responses write into `body`; streaming
// responses supply a producer that emits chunk bodies after the headers have
// been sent (DataChunk -> JSON -> HTTP chunked transfer).
//===----------------------------------------------------------------------===//
#pragma once

#include <functional>
#include <map>
#include <string>

namespace duckdb_odata {

using HttpChunkWriter = std::function<void(const std::string &)>;
using HttpStreamProducer = std::function<void(const HttpChunkWriter &)>;

struct HttpResponse {
	int status = 200;
	std::map<std::string, std::string> headers;
	std::string body;
	// Empty for buffered responses. The server sends headers first, then calls
	// the producer, then terminates the chunked body.
	HttpStreamProducer stream;
	bool keep_alive = false;

	std::string ToWire(const std::string &http_version = "HTTP/1.1") const;
};

// Well-known status phrases
const char *HttpStatusPhrase(int status);

} // namespace duckdb_odata
