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

struct Url {
	std::string scheme;   // "http" or "https"
	std::string host;     // without brackets for IPv6 literals
	int port = 0;
	std::string target;   // path + query, always starts with '/'
};

struct Request {
	std::string method = "GET";
	std::string url;
	std::vector<std::pair<std::string, std::string>> headers;
	std::string body;
	int timeoutMs = 10000;
	bool insecureTls = false;   // accept self-signed / mismatched certificates (development only)
};

struct Response {
	int status = 0;
	std::map<std::string, std::string> headers;   // lower-case header names
	std::string body;
	std::string error;                            // transport error text when Perform() fails
};

bool ParseUrl(const std::string& url, Url& out);

// Returns false only on transport failure (DNS, connect, TLS, timeout). HTTP error codes return true.
bool Perform(const Request& req, Response& resp);

std::string UrlEncode(const std::string& s);

// Appends "action=<name>" (and optional extra query) to a server endpoint URL.
std::string BuildActionUrl(const std::string& endpoint, const std::string& action,
						   const std::string& extraQuery = std::string());

// Best-effort local IP address used to reach the given host (no packets are sent).
std::string LocalAddressTowards(const std::string& host, int port);

// True when this build can talk to https:// endpoints.
bool HttpsSupported();

} // namespace http
} // namespace iot
