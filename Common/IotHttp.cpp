// IotHttp.cpp - see IotHttp.h
#include "IotHttp.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winhttp.h>
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "winhttp.lib")
typedef SOCKET sock_t;
#define IOT_INVALID_SOCK INVALID_SOCKET
#define IOT_CLOSESOCK closesocket
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
typedef int sock_t;
#define IOT_INVALID_SOCK (-1)
#define IOT_CLOSESOCK ::close
#ifdef IOT_HAVE_OPENSSL
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#endif
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace iot {
namespace http {

namespace {

std::string ToLower(std::string s) {
	std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return s;
}

std::string Trim(const std::string& s) {
	size_t b = s.find_first_not_of(" \t\r\n");
	if (b == std::string::npos) return std::string();
	size_t e = s.find_last_not_of(" \t\r\n");
	return s.substr(b, e - b + 1);
}

void EnsureNetInit() {
#ifdef _WIN32
	static std::once_flag once;
	std::call_once(once, [] {
		WSADATA wsa;
		WSAStartup(MAKEWORD(2, 2), &wsa);
	});
#endif
}

void ParseHeaderBlock(const std::string& block, Response& resp) {
	size_t pos = 0;
	bool first = true;
	while (pos < block.size()) {
		size_t eol = block.find("\r\n", pos);
		if (eol == std::string::npos) eol = block.size();
		std::string line = block.substr(pos, eol - pos);
		pos = eol + 2;
		if (line.empty()) continue;
		if (first) {
			first = false;
			// HTTP/1.1 200 OK
			size_t sp = line.find(' ');
			if (sp != std::string::npos) resp.status = std::atoi(line.c_str() + sp + 1);
			continue;
		}
		size_t colon = line.find(':');
		if (colon == std::string::npos) continue;
		resp.headers[ToLower(Trim(line.substr(0, colon)))] = Trim(line.substr(colon + 1));
	}
}

bool DecodeChunked(const std::string& in, std::string& out) {
	size_t pos = 0;
	out.clear();
	for (;;) {
		size_t eol = in.find("\r\n", pos);
		if (eol == std::string::npos) return false;
		std::string sizeLine = in.substr(pos, eol - pos);
		size_t semi = sizeLine.find(';');
		if (semi != std::string::npos) sizeLine.resize(semi);
		char* endp = nullptr;
		unsigned long long n = std::strtoull(Trim(sizeLine).c_str(), &endp, 16);
		pos = eol + 2;
		if (n == 0) return true;
		if (pos + n > in.size()) return false;
		out.append(in, pos, static_cast<size_t>(n));
		pos += static_cast<size_t>(n) + 2;
	}
}

// ---------------------------------------------------------------- sockets

class Stream {
public:
	virtual ~Stream() = default;
	virtual bool SendAll(const char* data, size_t len) = 0;
	virtual int Recv(char* buf, size_t len) = 0;   // >0 bytes, 0 closed, <0 error
};

void SetBlocking(sock_t s, bool blocking) {
#ifdef _WIN32
	u_long mode = blocking ? 0 : 1;
	ioctlsocket(s, FIONBIO, &mode);
#else
	int flags = fcntl(s, F_GETFL, 0);
	fcntl(s, F_SETFL, blocking ? (flags & ~O_NONBLOCK) : (flags | O_NONBLOCK));
#endif
}

void SetTimeouts(sock_t s, int timeoutMs) {
#ifdef _WIN32
	DWORD tv = static_cast<DWORD>(timeoutMs);
#else
	timeval tv;
	tv.tv_sec = timeoutMs / 1000;
	tv.tv_usec = (timeoutMs % 1000) * 1000;
#endif
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
	setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#ifdef SO_NOSIGPIPE
	int one = 1;
	setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
}

sock_t ConnectTcp(const std::string& host, int port, int timeoutMs, std::string& err) {
	EnsureNetInit();
	addrinfo hints;
	std::memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	addrinfo* res = nullptr;
	std::string portStr = std::to_string(port);
	int rc = getaddrinfo(host.c_str(), portStr.c_str(), &hints, &res);
	if (rc != 0 || !res) {
		err = "cannot resolve host '" + host + "'";
		return IOT_INVALID_SOCK;
	}
	sock_t result = IOT_INVALID_SOCK;
	for (addrinfo* ai = res; ai; ai = ai->ai_next) {
		sock_t s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
		if (s == IOT_INVALID_SOCK) continue;
		SetBlocking(s, false);
		int c = connect(s, ai->ai_addr, static_cast<int>(ai->ai_addrlen));
		bool ok = (c == 0);
		if (!ok) {
#ifdef _WIN32
			bool pending = WSAGetLastError() == WSAEWOULDBLOCK;
#else
			bool pending = errno == EINPROGRESS;
#endif
			if (pending) {
				fd_set wfds, efds;
				FD_ZERO(&wfds);
				FD_ZERO(&efds);
				FD_SET(s, &wfds);
				FD_SET(s, &efds);
				timeval tv;
				tv.tv_sec = timeoutMs / 1000;
				tv.tv_usec = (timeoutMs % 1000) * 1000;
				int sel = select(static_cast<int>(s + 1), nullptr, &wfds, &efds, &tv);
				if (sel > 0 && FD_ISSET(s, &wfds)) {
					int soErr = 0;
					socklen_t len = sizeof(soErr);
					getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soErr), &len);
					ok = (soErr == 0);
				}
			}
		}
		if (ok) {
			SetBlocking(s, true);
			SetTimeouts(s, timeoutMs);
			result = s;
			break;
		}
		IOT_CLOSESOCK(s);
	}
	freeaddrinfo(res);
	if (result == IOT_INVALID_SOCK) err = "cannot connect to " + host + ":" + portStr;
	return result;
}

class PlainStream : public Stream {
public:
	explicit PlainStream(sock_t s) : s_(s) {}
	~PlainStream() override { IOT_CLOSESOCK(s_); }
	bool SendAll(const char* data, size_t len) override {
		while (len > 0) {
			int n = send(s_, data, static_cast<int>(std::min<size_t>(len, 1 << 20)), MSG_NOSIGNAL);
			if (n <= 0) return false;
			data += n;
			len -= static_cast<size_t>(n);
		}
		return true;
	}
	int Recv(char* buf, size_t len) override {
		return static_cast<int>(recv(s_, buf, static_cast<int>(len), 0));
	}
private:
	sock_t s_;
};

#if !defined(_WIN32) && defined(IOT_HAVE_OPENSSL)
class TlsStream : public Stream {
public:
	~TlsStream() override {
		if (ssl_) { SSL_shutdown(ssl_); SSL_free(ssl_); }
		if (ctx_) SSL_CTX_free(ctx_);
		if (s_ != IOT_INVALID_SOCK) IOT_CLOSESOCK(s_);
	}
	bool Open(sock_t s, const std::string& host, bool insecure, std::string& err) {
		s_ = s;
		ctx_ = SSL_CTX_new(TLS_client_method());
		if (!ctx_) { err = "SSL_CTX_new failed"; return false; }
		SSL_CTX_set_default_verify_paths(ctx_);
		SSL_CTX_set_verify(ctx_, insecure ? SSL_VERIFY_NONE : SSL_VERIFY_PEER, nullptr);
		ssl_ = SSL_new(ctx_);
		if (!ssl_) { err = "SSL_new failed"; return false; }
		SSL_set_fd(ssl_, static_cast<int>(s));
		SSL_set_tlsext_host_name(ssl_, host.c_str());
		if (!insecure) SSL_set1_host(ssl_, host.c_str());
		if (SSL_connect(ssl_) != 1) {
			char buf[256];
			ERR_error_string_n(ERR_get_error(), buf, sizeof(buf));
			err = std::string("TLS handshake failed: ") + buf;
			return false;
		}
		return true;
	}
	bool SendAll(const char* data, size_t len) override {
		while (len > 0) {
			int n = SSL_write(ssl_, data, static_cast<int>(std::min<size_t>(len, 1 << 20)));
			if (n <= 0) return false;
			data += n;
			len -= static_cast<size_t>(n);
		}
		return true;
	}
	int Recv(char* buf, size_t len) override {
		int n = SSL_read(ssl_, buf, static_cast<int>(len));
		if (n > 0) return n;
		int e = SSL_get_error(ssl_, n);
		return (e == SSL_ERROR_ZERO_RETURN) ? 0 : -1;
	}
private:
	sock_t s_ = IOT_INVALID_SOCK;
	SSL_CTX* ctx_ = nullptr;
	SSL* ssl_ = nullptr;
};
#endif

bool PerformOverStream(Stream& stream, const Url& u, const Request& req, Response& resp) {
	std::string hostHeader = (u.host.find(':') != std::string::npos) ? "[" + u.host + "]" : u.host;
	bool defaultPort = (u.scheme == "http" && u.port == 80) || (u.scheme == "https" && u.port == 443);
	if (!defaultPort) hostHeader += ":" + std::to_string(u.port);

	std::string head = req.method + " " + u.target + " HTTP/1.1\r\n";
	head += "Host: " + hostHeader + "\r\n";
	head += "User-Agent: IOT-HTTP/1.0\r\n";
	head += "Accept: */*\r\n";
	head += "Connection: close\r\n";
	if (!req.body.empty() || req.method == "POST" || req.method == "PUT")
		head += "Content-Length: " + std::to_string(req.body.size()) + "\r\n";
	for (const auto& h : req.headers) head += h.first + ": " + h.second + "\r\n";
	head += "\r\n";

	if (!stream.SendAll(head.data(), head.size()) ||
		(!req.body.empty() && !stream.SendAll(req.body.data(), req.body.size()))) {
		resp.error = "send failed";
		return false;
	}

	std::string raw;
	char buf[16384];
	size_t headerEnd = std::string::npos;
	long long contentLength = -1;
	bool chunked = false;
	auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(req.timeoutMs * 3);
	for (;;) {
		int n = stream.Recv(buf, sizeof(buf));
		if (n < 0) {
			if (headerEnd == std::string::npos) { resp.error = "receive failed or timed out"; return false; }
			break;
		}
		if (n == 0) break;
		raw.append(buf, static_cast<size_t>(n));
		if (headerEnd == std::string::npos) {
			headerEnd = raw.find("\r\n\r\n");
			if (headerEnd != std::string::npos) {
				ParseHeaderBlock(raw.substr(0, headerEnd + 2), resp);
				auto it = resp.headers.find("content-length");
				if (it != resp.headers.end()) contentLength = std::atoll(it->second.c_str());
				auto te = resp.headers.find("transfer-encoding");
				chunked = te != resp.headers.end() && ToLower(te->second).find("chunked") != std::string::npos;
			}
		}
		if (headerEnd != std::string::npos) {
			size_t bodyLen = raw.size() - (headerEnd + 4);
			if (!chunked && contentLength >= 0 && static_cast<long long>(bodyLen) >= contentLength) break;
			if (chunked && raw.size() >= 5 && raw.compare(raw.size() - 5, 5, "0\r\n\r\n") == 0) break;
		}
		if (std::chrono::steady_clock::now() > deadline) break;
	}
	if (headerEnd == std::string::npos) {
		resp.error = "invalid HTTP response";
		return false;
	}
	std::string body = raw.substr(headerEnd + 4);
	if (chunked) {
		if (!DecodeChunked(body, resp.body)) { resp.error = "bad chunked encoding"; return false; }
	} else {
		if (contentLength >= 0 && static_cast<long long>(body.size()) > contentLength)
			body.resize(static_cast<size_t>(contentLength));
		resp.body.swap(body);
	}
	return true;
}

// ---------------------------------------------------------------- WinHTTP (https on Windows)

#ifdef _WIN32
std::wstring Widen(const std::string& s) {
	if (s.empty()) return std::wstring();
	int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
	std::wstring w(static_cast<size_t>(n), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &w[0], n);
	return w;
}

std::string Narrow(const std::wstring& w) {
	if (w.empty()) return std::string();
	int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
	std::string s(static_cast<size_t>(n), '\0');
	WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &s[0], n, nullptr, nullptr);
	return s;
}

struct WinHttpHandle {
	HINTERNET h = nullptr;
	~WinHttpHandle() { if (h) WinHttpCloseHandle(h); }
};

bool PerformWinHttp(const Url& u, const Request& req, Response& resp) {
	WinHttpHandle session, connect, request;
	session.h = WinHttpOpen(L"IOT-HTTP/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
							WINHTTP_NO_PROXY_BYPASS, 0);
	if (!session.h) { resp.error = "WinHttpOpen failed"; return false; }
	WinHttpSetTimeouts(session.h, req.timeoutMs, req.timeoutMs, req.timeoutMs, req.timeoutMs);
	connect.h = WinHttpConnect(session.h, Widen(u.host).c_str(), static_cast<INTERNET_PORT>(u.port), 0);
	if (!connect.h) { resp.error = "cannot connect to " + u.host; return false; }
	request.h = WinHttpOpenRequest(connect.h, Widen(req.method).c_str(), Widen(u.target).c_str(), nullptr,
								   WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
								   u.scheme == "https" ? WINHTTP_FLAG_SECURE : 0);
	if (!request.h) { resp.error = "WinHttpOpenRequest failed"; return false; }
	if (req.insecureTls) {
		DWORD flags = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_DATE_INVALID |
					  SECURITY_FLAG_IGNORE_CERT_CN_INVALID | SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;
		WinHttpSetOption(request.h, WINHTTP_OPTION_SECURITY_FLAGS, &flags, sizeof(flags));
	}
	std::wstring headers;
	for (const auto& h : req.headers) headers += Widen(h.first + ": " + h.second + "\r\n");
	BOOL ok = WinHttpSendRequest(request.h, headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str(),
								 headers.empty() ? 0 : static_cast<DWORD>(-1L),
								 req.body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(req.body.data()),
								 static_cast<DWORD>(req.body.size()), static_cast<DWORD>(req.body.size()), 0);
	if (!ok || !WinHttpReceiveResponse(request.h, nullptr)) {
		resp.error = "HTTPS request failed (WinHTTP error " + std::to_string(GetLastError()) + ")";
		return false;
	}
	DWORD status = 0, size = sizeof(status);
	WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
						WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX);
	resp.status = static_cast<int>(status);

	DWORD hdrLen = 0;
	WinHttpQueryHeaders(request.h, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, nullptr,
						&hdrLen, WINHTTP_NO_HEADER_INDEX);
	if (hdrLen > 0) {
		std::wstring raw(hdrLen / sizeof(wchar_t), L'\0');
		if (WinHttpQueryHeaders(request.h, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, &raw[0],
								&hdrLen, WINHTTP_NO_HEADER_INDEX)) {
			raw.resize(hdrLen / sizeof(wchar_t));
			int keep = resp.status;
			ParseHeaderBlock(Narrow(raw), resp);
			resp.status = keep;
		}
	}

	for (;;) {
		DWORD avail = 0;
		if (!WinHttpQueryDataAvailable(request.h, &avail)) { resp.error = "read failed"; return false; }
		if (avail == 0) break;
		size_t old = resp.body.size();
		resp.body.resize(old + avail);
		DWORD read = 0;
		if (!WinHttpReadData(request.h, &resp.body[old], avail, &read)) { resp.error = "read failed"; return false; }
		resp.body.resize(old + read);
		if (read == 0) break;
	}
	return true;
}
#endif

} // namespace

bool ParseUrl(const std::string& url, Url& out) {
	size_t p = url.find("://");
	if (p == std::string::npos) return false;
	out.scheme = ToLower(url.substr(0, p));
	if (out.scheme != "http" && out.scheme != "https") return false;
	size_t hostStart = p + 3;
	size_t pathStart = url.find_first_of("/?#", hostStart);
	std::string authority = url.substr(hostStart, pathStart == std::string::npos ? std::string::npos : pathStart - hostStart);
	size_t at = authority.rfind('@');
	if (at != std::string::npos) authority = authority.substr(at + 1);
	out.port = out.scheme == "https" ? 443 : 80;
	if (!authority.empty() && authority[0] == '[') {
		size_t rb = authority.find(']');
		if (rb == std::string::npos) return false;
		out.host = authority.substr(1, rb - 1);
		if (rb + 1 < authority.size() && authority[rb + 1] == ':') out.port = std::atoi(authority.c_str() + rb + 2);
	} else {
		size_t colon = authority.rfind(':');
		if (colon != std::string::npos) {
			out.host = authority.substr(0, colon);
			out.port = std::atoi(authority.c_str() + colon + 1);
		} else {
			out.host = authority;
		}
	}
	if (out.host.empty() || out.port <= 0 || out.port > 65535) return false;
	out.target = pathStart == std::string::npos ? "/" : url.substr(pathStart);
	size_t hash = out.target.find('#');
	if (hash != std::string::npos) out.target.resize(hash);
	if (out.target.empty() || out.target[0] != '/') out.target = "/" + out.target;
	return true;
}

bool HttpsSupported() {
#if defined(_WIN32) || defined(IOT_HAVE_OPENSSL)
	return true;
#else
	return false;
#endif
}

bool Perform(const Request& req, Response& resp) {
	resp = Response();
	Url u;
	if (!ParseUrl(req.url, u)) {
		resp.error = "invalid URL: " + req.url;
		return false;
	}
	if (u.scheme == "https") {
#ifdef _WIN32
		return PerformWinHttp(u, req, resp);
#elif defined(IOT_HAVE_OPENSSL)
		sock_t s = ConnectTcp(u.host, u.port, req.timeoutMs, resp.error);
		if (s == IOT_INVALID_SOCK) return false;
		TlsStream tls;
		if (!tls.Open(s, u.host, req.insecureTls, resp.error)) return false;
		return PerformOverStream(tls, u, req, resp);
#else
		resp.error = "https is not supported in this build (rebuild with OpenSSL)";
		return false;
#endif
	}
	sock_t s = ConnectTcp(u.host, u.port, req.timeoutMs, resp.error);
	if (s == IOT_INVALID_SOCK) return false;
	PlainStream plain(s);
	return PerformOverStream(plain, u, req, resp);
}

std::string UrlEncode(const std::string& s) {
	static const char* hex = "0123456789ABCDEF";
	std::string out;
	for (unsigned char c : s) {
		if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += static_cast<char>(c);
		else {
			out += '%';
			out += hex[c >> 4];
			out += hex[c & 15];
		}
	}
	return out;
}

std::string BuildActionUrl(const std::string& endpoint, const std::string& action, const std::string& extraQuery) {
	std::string url = endpoint;
	size_t hash = url.find('#');
	if (hash != std::string::npos) url.resize(hash);
	url += (url.find('?') == std::string::npos) ? '?' : '&';
	url += "action=" + UrlEncode(action);
	if (!extraQuery.empty()) url += "&" + extraQuery;
	return url;
}

std::string LocalAddressTowards(const std::string& host, int port) {
	EnsureNetInit();
	addrinfo hints;
	std::memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_DGRAM;
	addrinfo* res = nullptr;
	if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 || !res) return std::string();
	std::string result;
	sock_t s = socket(res->ai_family, SOCK_DGRAM, 0);
	if (s != IOT_INVALID_SOCK) {
		if (connect(s, res->ai_addr, static_cast<int>(res->ai_addrlen)) == 0) {
			sockaddr_storage ss;
			socklen_t len = sizeof(ss);
			if (getsockname(s, reinterpret_cast<sockaddr*>(&ss), &len) == 0) {
				char buf[INET6_ADDRSTRLEN] = { 0 };
				if (ss.ss_family == AF_INET)
					inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(&ss)->sin_addr, buf, sizeof(buf));
				else if (ss.ss_family == AF_INET6)
					inet_ntop(AF_INET6, &reinterpret_cast<sockaddr_in6*>(&ss)->sin6_addr, buf, sizeof(buf));
				result = buf;
			}
		}
		IOT_CLOSESOCK(s);
	}
	freeaddrinfo(res);
	return result;
}

} // namespace http
} // namespace iot
