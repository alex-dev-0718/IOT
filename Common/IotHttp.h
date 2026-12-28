// IotHttp.h - minimal HTTP/HTTPS client built only on OS-provided facilities.
//   http://  : BSD sockets / Winsock (all platforms)
//   https:// : WinHTTP on Windows, OpenSSL on Linux/macOS (when IOT_HAVE_OPENSSL is defined)
#pragma once

#include <map>
#include <string>
#include <utility>
#include <vector>

namespace iot {
namespace http {

// Components of an absolute http/https URL, filled by ParseUrl(). User info ("user:pass@") and the
// "#fragment" are dropped because they are never sent to the server.
struct Url {
	std::string scheme;   // "http" or "https"
	std::string host;     // without brackets for IPv6 literals
	int port = 0;         // explicit port, or the scheme default (80 / 443); 1..65535 after ParseUrl()
	std::string target;   // path + query, always starts with '/'
};

// Everything needed to issue one HTTP request with Perform(). Filled in by the caller.
struct Request {
	std::string method = "GET";                                 // HTTP verb, sent verbatim ("GET", "POST", ...)
	std::string url;                                            // absolute http:// or https:// URL
	std::vector<std::pair<std::string, std::string>> headers;   // extra headers (name, value), sent in order
	std::string body;                                           // request body; Content-Length is added automatically
	int timeoutMs = 10000;   // per-operation timeout in ms (connect, each send/recv); whole response capped at 3x
	bool insecureTls = false;   // accept self-signed / mismatched certificates (development only)
};

// Result of Perform(). Reset to defaults at the start of every Perform() call.
struct Response {
	int status = 0;                               // HTTP status code (200, 404, ...); 0 if no response was parsed
	std::map<std::string, std::string> headers;   // lower-case header names
	std::string body;                             // decoded body (chunked transfer encoding already removed)
	std::string error;                            // transport error text when Perform() fails
};

// Splits an absolute URL into scheme/host/port/target.
//   url : e.g. "http://[::1]:8080/iot/server.php?x=1"; only http and https schemes are accepted.
//   out : receives the parts (may be partially written even when false is returned).
// Returns false for unsupported schemes, missing host, bad IPv6 brackets or a port outside 1..65535.
bool ParseUrl(const std::string& url, Url& out);

// Executes one blocking HTTP/1.1 request ("Connection: close", no redirects followed, no keep-alive).
//   req  : request description; req.url selects plain sockets (http) or TLS (https).
//   resp : reset, then filled with status, lower-cased headers and body, or error text on failure.
// Returns false only on transport failure (DNS, connect, TLS, timeout). HTTP error codes return true.
// Thread-safe: each call uses its own socket/handles, so many calls may run in parallel.
bool Perform(const Request& req, Response& resp);

// Percent-encodes s for use in a query string: keeps RFC 3986 unreserved characters (A-Z a-z 0-9 - _ . ~)
// and turns every other byte (including UTF-8 bytes and spaces) into %XX with upper-case hex.
std::string UrlEncode(const std::string& s);

// Appends "action=<name>" (and optional extra query) to a server endpoint URL.
//   endpoint   : server script URL, may already contain a query; any "#fragment" is removed.
//   action     : action name, URL-encoded by this function.
//   extraQuery : already-encoded "k=v&k2=v2" text appended after the action, or empty.
// Uses '?' or '&' as appropriate. Example: BuildActionUrl("http://h/s.php", "ping") -> "http://h/s.php?action=ping".
std::string BuildActionUrl(const std::string& endpoint, const std::string& action,
						   const std::string& extraQuery = std::string());

// Best-effort local IP address used to reach the given host (no packets are sent).
//   host, port : remote endpoint (name or literal); the OS routing table picks the outgoing interface.
// Works by connect()ing a UDP socket and reading its local address. Returns "" if the host cannot be
// resolved or no route exists; may return an IPv4 or IPv6 literal.
std::string LocalAddressTowards(const std::string& host, int port);

// True when this build can talk to https:// endpoints (always on Windows; on other platforms only when
// compiled with IOT_HAVE_OPENSSL). Decided at compile time.
bool HttpsSupported();

} // namespace http
} // namespace iot
