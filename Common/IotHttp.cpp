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

// Platform socket layer. Both branches define the same three names so the code below is portable:
//   sock_t            native socket handle type (SOCKET on Windows, int file descriptor on POSIX)
//   IOT_INVALID_SOCK  value returned by socket()/ConnectTcp() on failure
//   IOT_CLOSESOCK     function that closes a socket handle
#ifdef _WIN32
// Trim windows.h and stop it from defining min/max macros that break std::min/std::max.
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
// Link Winsock and WinHTTP automatically (MSVC), so projects do not need to list the libraries.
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
// OpenSSL is optional on Linux/macOS: define IOT_HAVE_OPENSSL (and link libssl/libcrypto) to enable https.
#ifdef IOT_HAVE_OPENSSL
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#endif
#endif

// MSG_NOSIGNAL (Linux) stops send() raising SIGPIPE on a closed connection. Where it does not exist it
// becomes 0; macOS uses SO_NOSIGPIPE instead (see SetTimeouts) and Windows has no SIGPIPE.
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace iot {
namespace http {

// Internal helpers, not visible outside this translation unit.
namespace {

// Returns an ASCII lower-cased copy of s (used for header names and URL schemes).
std::string ToLower(std::string s) {
	std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return s;
}

// Returns s without leading/trailing spaces, tabs, CR and LF; "" if s is all whitespace.
std::string Trim(const std::string& s) {
	size_t b = s.find_first_not_of(" \t\r\n");
	if (b == std::string::npos) return std::string();
	size_t e = s.find_last_not_of(" \t\r\n");
	return s.substr(b, e - b + 1);
}

// Initialises Winsock 2.2 once per process (thread-safe via call_once); no-op on POSIX.
// WSACleanup is intentionally never called - the OS releases Winsock at process exit.
void EnsureNetInit() {
#ifdef _WIN32
	static std::once_flag once;   // guards the single WSAStartup call
	std::call_once(once, [] {
		WSADATA wsa;
		WSAStartup(MAKEWORD(2, 2), &wsa);
	});
#endif
}

// Parses a raw CRLF-separated header block into resp.
//   block : status line followed by "Name: value" lines (the terminating blank line is optional).
//   resp  : resp.status is set from the status line; headers are stored with lower-cased, trimmed names.
// Repeated headers keep only the last value. Malformed lines are skipped silently.
void ParseHeaderBlock(const std::string& block, Response& resp) {
	size_t pos = 0;       // start of the current line in block
	bool first = true;    // the first non-empty line is the status line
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

// Decodes an HTTP/1.1 "Transfer-Encoding: chunked" body.
//   in  : raw body bytes after the header block.
//   out : cleared, then receives the concatenated chunk data.
// Returns true when the terminating 0-size chunk is reached, false if the data is truncated/malformed.
// Trailer headers after the last chunk are ignored.
bool DecodeChunked(const std::string& in, std::string& out) {
	size_t pos = 0;   // read offset into in
	out.clear();
	// Each chunk: "<hex size>[;extensions]\r\n<size bytes>\r\n"; the stream ends with a size of 0.
	for (;;) {
		size_t eol = in.find("\r\n", pos);
		if (eol == std::string::npos) return false;
		std::string sizeLine = in.substr(pos, eol - pos);
		size_t semi = sizeLine.find(';');
		if (semi != std::string::npos) sizeLine.resize(semi);   // drop chunk extensions
		char* endp = nullptr;
		// n = chunk size in bytes, written in hex.
		unsigned long long n = std::strtoull(Trim(sizeLine).c_str(), &endp, 16);
		pos = eol + 2;
		if (n == 0) return true;
		if (pos + n > in.size()) return false;
		out.append(in, pos, static_cast<size_t>(n));
		pos += static_cast<size_t>(n) + 2;   // skip the data and its trailing CRLF
	}
}

// ---------------------------------------------------------------- sockets

// Abstract byte stream over a connected socket, so the HTTP/1.1 code in PerformOverStream() works the
// same for plain TCP (PlainStream) and OpenSSL TLS (TlsStream). The stream owns and closes the socket.
class Stream {
public:
	virtual ~Stream() = default;
	// Sends all len bytes of data, looping over partial writes. Returns false on any send error/timeout.
	virtual bool SendAll(const char* data, size_t len) = 0;
	// Receives up to len bytes into buf (blocks up to the socket receive timeout).
	virtual int Recv(char* buf, size_t len) = 0;   // >0 bytes, 0 closed, <0 error
};

// Switches socket s between blocking (true) and non-blocking (false) mode.
void SetBlocking(sock_t s, bool blocking) {
#ifdef _WIN32
	u_long mode = blocking ? 0 : 1;
	ioctlsocket(s, FIONBIO, &mode);
#else
	int flags = fcntl(s, F_GETFL, 0);
	fcntl(s, F_SETFL, blocking ? (flags & ~O_NONBLOCK) : (flags | O_NONBLOCK));
#endif
}

// Applies timeoutMs (milliseconds) as both receive and send timeout on blocking socket s, so a stalled
// peer makes recv()/send() fail instead of hanging. On macOS also disables SIGPIPE for this socket.
void SetTimeouts(sock_t s, int timeoutMs) {
#ifdef _WIN32
	DWORD tv = static_cast<DWORD>(timeoutMs);   // Winsock expects a DWORD in milliseconds
#else
	// POSIX expects a struct timeval (seconds + microseconds).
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

// Resolves host and opens a TCP connection with a bounded connect time.
//   host      : DNS name or IPv4/IPv6 literal (no brackets).
//   port      : TCP port.
//   timeoutMs : max time per resolved address for connect, then used as the socket send/recv timeout.
//   err       : set to a human-readable message on failure.
// Tries every address returned by getaddrinfo in order (IPv4 and IPv6). Returns a connected, blocking
// socket owned by the caller, or IOT_INVALID_SOCK. Note: DNS resolution itself is not time-limited.
sock_t ConnectTcp(const std::string& host, int port, int timeoutMs, std::string& err) {
	EnsureNetInit();
	addrinfo hints;
	std::memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	addrinfo* res = nullptr;   // linked list of resolved addresses, freed with freeaddrinfo below
	std::string portStr = std::to_string(port);
	int rc = getaddrinfo(host.c_str(), portStr.c_str(), &hints, &res);
	if (rc != 0 || !res) {
		err = "cannot resolve host '" + host + "'";
		return IOT_INVALID_SOCK;
	}
	sock_t result = IOT_INVALID_SOCK;   // first socket that connected successfully
	for (addrinfo* ai = res; ai; ai = ai->ai_next) {
		sock_t s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
		if (s == IOT_INVALID_SOCK) continue;
		// Non-blocking connect + select() lets us enforce timeoutMs; a blocking connect() could hang for
		// the OS default (often 20+ seconds) on unreachable hosts.
		SetBlocking(s, false);
		int c = connect(s, ai->ai_addr, static_cast<int>(ai->ai_addrlen));
		bool ok = (c == 0);   // immediate success is possible, e.g. for loopback
		if (!ok) {
			// "Would block"/"in progress" means the handshake is under way; anything else is a hard failure.
#ifdef _WIN32
			bool pending = WSAGetLastError() == WSAEWOULDBLOCK;
#else
			bool pending = errno == EINPROGRESS;
#endif
			if (pending) {
				// Wait until the socket becomes writable (connected or failed) or an exception is
				// signalled (Windows reports failed connects via efds), up to timeoutMs.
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
					// Writable does not imply success on POSIX: SO_ERROR holds the real connect result.
					int soErr = 0;
					socklen_t len = sizeof(soErr);
					getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soErr), &len);
					ok = (soErr == 0);
				}
			}
		}
		if (ok) {
			// Back to blocking mode; from now on SO_RCVTIMEO/SO_SNDTIMEO bound each I/O call.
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

// Unencrypted stream over a connected TCP socket (used for http://).
class PlainStream : public Stream {
public:
	// Takes ownership of the connected socket s; it is closed by the destructor.
	explicit PlainStream(sock_t s) : s_(s) {}
	// Closes the socket.
	~PlainStream() override { IOT_CLOSESOCK(s_); }
	// Sends in pieces of at most 1 MiB (send() takes an int length) until everything is written.
	bool SendAll(const char* data, size_t len) override {
		while (len > 0) {
			int n = send(s_, data, static_cast<int>(std::min<size_t>(len, 1 << 20)), MSG_NOSIGNAL);
			if (n <= 0) return false;
			data += n;
			len -= static_cast<size_t>(n);
		}
		return true;
	}
	// Thin wrapper around recv(): >0 bytes read, 0 peer closed, <0 error or receive timeout.
	int Recv(char* buf, size_t len) override {
		return static_cast<int>(recv(s_, buf, static_cast<int>(len), 0));
	}
private:
	sock_t s_;   // owned, connected TCP socket
};

// TLS stream via OpenSSL, used for https:// on Linux/macOS only (Windows uses WinHTTP instead).
#if !defined(_WIN32) && defined(IOT_HAVE_OPENSSL)
class TlsStream : public Stream {
public:
	// Sends close_notify (best effort) and frees the SSL objects, then closes the socket.
	// Safe to run after a failed Open(): each resource is released only if it was created.
	~TlsStream() override {
		if (ssl_) { SSL_shutdown(ssl_); SSL_free(ssl_); }
		if (ctx_) SSL_CTX_free(ctx_);
		if (s_ != IOT_INVALID_SOCK) IOT_CLOSESOCK(s_);
	}
	// Performs the TLS client handshake on an already connected socket.
	//   s        : connected TCP socket; ownership passes to this object even if Open() fails.
	//   host     : server name, sent as SNI and (unless insecure) checked against the certificate.
	//   insecure : true = skip certificate chain and host name verification (development only).
	//   err      : receives an error description on failure.
	// Returns true when the handshake succeeded. Uses the system default CA store.
	bool Open(sock_t s, const std::string& host, bool insecure, std::string& err) {
		s_ = s;
		ctx_ = SSL_CTX_new(TLS_client_method());
		if (!ctx_) { err = "SSL_CTX_new failed"; return false; }
		SSL_CTX_set_default_verify_paths(ctx_);
		SSL_CTX_set_verify(ctx_, insecure ? SSL_VERIFY_NONE : SSL_VERIFY_PEER, nullptr);
		ssl_ = SSL_new(ctx_);
		if (!ssl_) { err = "SSL_new failed"; return false; }
		SSL_set_fd(ssl_, static_cast<int>(s));
		SSL_set_tlsext_host_name(ssl_, host.c_str());              // SNI, needed by virtual-hosted servers
		if (!insecure) SSL_set1_host(ssl_, host.c_str());          // verify certificate CN/SAN matches host
		if (SSL_connect(ssl_) != 1) {
			char buf[256];   // text of the first queued OpenSSL error
			ERR_error_string_n(ERR_get_error(), buf, sizeof(buf));
			err = std::string("TLS handshake failed: ") + buf;
			return false;
		}
		return true;
	}
	// Encrypts and sends everything, at most 1 MiB per SSL_write call.
	bool SendAll(const char* data, size_t len) override {
		while (len > 0) {
			int n = SSL_write(ssl_, data, static_cast<int>(std::min<size_t>(len, 1 << 20)));
			if (n <= 0) return false;
			data += n;
			len -= static_cast<size_t>(n);
		}
		return true;
	}
	// Reads decrypted data. A clean TLS close_notify maps to 0 (end of stream); any other failure,
	// including a socket timeout, maps to -1.
	int Recv(char* buf, size_t len) override {
		int n = SSL_read(ssl_, buf, static_cast<int>(len));
		if (n > 0) return n;
		int e = SSL_get_error(ssl_, n);
		return (e == SSL_ERROR_ZERO_RETURN) ? 0 : -1;
	}
private:
	sock_t s_ = IOT_INVALID_SOCK;   // owned TCP socket underneath the TLS session
	SSL_CTX* ctx_ = nullptr;        // per-connection OpenSSL context (verify settings, CA paths)
	SSL* ssl_ = nullptr;            // TLS session bound to s_
};
#endif

// Sends an HTTP/1.1 request over an open stream and reads the full response.
//   stream : connected plain or TLS stream (not closed here; the owner's destructor does that).
//   u      : parsed request URL (for the request line and Host header).
//   req    : method, extra headers, body and timeout.
//   resp   : receives status, headers and decoded body, or error text.
// Returns false on send failure, no/invalid response header, or broken chunked encoding. A response
// cut short after the headers (timeout, overall deadline) is returned as-is with true.
bool PerformOverStream(Stream& stream, const Url& u, const Request& req, Response& resp) {
	// Host header: IPv6 literals need brackets, and the port is only included when non-default.
	std::string hostHeader = (u.host.find(':') != std::string::npos) ? "[" + u.host + "]" : u.host;
	bool defaultPort = (u.scheme == "http" && u.port == 80) || (u.scheme == "https" && u.port == 443);
	if (!defaultPort) hostHeader += ":" + std::to_string(u.port);

	// Build the request head. "Connection: close" lets us treat end-of-stream as end-of-response.
	std::string head = req.method + " " + u.target + " HTTP/1.1\r\n";
	head += "Host: " + hostHeader + "\r\n";
	head += "User-Agent: IOT-HTTP/1.0\r\n";
	head += "Accept: */*\r\n";
	head += "Connection: close\r\n";
	// POST/PUT always get Content-Length (even 0) because some servers reject them without it.
	if (!req.body.empty() || req.method == "POST" || req.method == "PUT")
		head += "Content-Length: " + std::to_string(req.body.size()) + "\r\n";
	for (const auto& h : req.headers) head += h.first + ": " + h.second + "\r\n";
	head += "\r\n";

	if (!stream.SendAll(head.data(), head.size()) ||
		(!req.body.empty() && !stream.SendAll(req.body.data(), req.body.size()))) {
		resp.error = "send failed";
		return false;
	}

	std::string raw;                          // everything received so far (headers + body)
	char buf[16384];                          // receive buffer for one Recv() call
	size_t headerEnd = std::string::npos;     // offset of "\r\n\r\n" in raw, npos until headers are complete
	long long contentLength = -1;             // Content-Length value, -1 when absent
	bool chunked = false;                     // Transfer-Encoding: chunked
	// Overall cap on the response read: each Recv() is bounded by timeoutMs, but a slow server trickling
	// data could otherwise keep us here forever; 3x leaves room for large bodies.
	auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(req.timeoutMs * 3);
	// Read until the server closes, the body is complete, or the deadline passes.
	for (;;) {
		int n = stream.Recv(buf, sizeof(buf));
		// Errors before the header arrives are fatal; after it, keep what we have (best effort).
		if (n < 0) {
			if (headerEnd == std::string::npos) { resp.error = "receive failed or timed out"; return false; }
			break;
		}
		if (n == 0) break;
		raw.append(buf, static_cast<size_t>(n));
		// Parse headers as soon as the blank line separating them from the body has arrived.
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
		// Stop early once the body is complete, so we do not wait for a server that keeps the
		// connection open: by Content-Length, or by the final "0\r\n\r\n" chunk (no trailers assumed).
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
	std::string body = raw.substr(headerEnd + 4);   // raw body bytes after the blank line
	if (chunked) {
		if (!DecodeChunked(body, resp.body)) { resp.error = "bad chunked encoding"; return false; }
	} else {
		// Discard any bytes beyond Content-Length.
		if (contentLength >= 0 && static_cast<long long>(body.size()) > contentLength)
			body.resize(static_cast<size_t>(contentLength));
		resp.body.swap(body);
	}
	return true;
}

// ---------------------------------------------------------------- WinHTTP (https on Windows)

#ifdef _WIN32
// Converts UTF-8 text to UTF-16 for the wide-character WinHTTP API. Returns "" for empty input.
std::wstring Widen(const std::string& s) {
	if (s.empty()) return std::wstring();
	int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
	std::wstring w(static_cast<size_t>(n), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &w[0], n);
	return w;
}

// Converts UTF-16 text (e.g. headers returned by WinHTTP) back to UTF-8. Returns "" for empty input.
std::string Narrow(const std::wstring& w) {
	if (w.empty()) return std::string();
	int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
	std::string s(static_cast<size_t>(n), '\0');
	WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &s[0], n, nullptr, nullptr);
	return s;
}

// RAII owner of one WinHTTP handle (session, connection or request): closes it on scope exit so every
// early return in PerformWinHttp cleans up. Not copyable in practice - never copy an instance.
struct WinHttpHandle {
	HINTERNET h = nullptr;   // the owned handle, nullptr if creation failed
	// Closes the handle if one was opened.
	~WinHttpHandle() { if (h) WinHttpCloseHandle(h); }
};

// Executes an http/https request through WinHTTP (Windows only; Perform() uses it for https).
//   u, req : parsed URL and request; resp : receives status, lower-cased headers and body, or error.
// Uses the system proxy configuration and the Windows certificate store; req.insecureTls disables
// certificate checks. Returns false on transport/TLS failure; HTTP error codes return true.
// Redirects are followed by WinHTTP's default policy, and bodies arrive already de-chunked.
bool PerformWinHttp(const Url& u, const Request& req, Response& resp) {
	// Declared in creation order so destructors close request -> connect -> session.
	WinHttpHandle session, connect, request;
	session.h = WinHttpOpen(L"IOT-HTTP/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
							WINHTTP_NO_PROXY_BYPASS, 0);
	if (!session.h) { resp.error = "WinHttpOpen failed"; return false; }
	// Same timeout for name resolution, connect, send and receive.
	WinHttpSetTimeouts(session.h, req.timeoutMs, req.timeoutMs, req.timeoutMs, req.timeoutMs);
	connect.h = WinHttpConnect(session.h, Widen(u.host).c_str(), static_cast<INTERNET_PORT>(u.port), 0);
	if (!connect.h) { resp.error = "cannot connect to " + u.host; return false; }
	request.h = WinHttpOpenRequest(connect.h, Widen(req.method).c_str(), Widen(u.target).c_str(), nullptr,
								   WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
								   u.scheme == "https" ? WINHTTP_FLAG_SECURE : 0);
	if (!request.h) { resp.error = "WinHttpOpenRequest failed"; return false; }
	if (req.insecureTls) {
		// Accept self-signed, expired, wrong-host and wrong-usage certificates (development only).
		DWORD flags = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_DATE_INVALID |
					  SECURITY_FLAG_IGNORE_CERT_CN_INVALID | SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;
		WinHttpSetOption(request.h, WINHTTP_OPTION_SECURITY_FLAGS, &flags, sizeof(flags));
	}
	// Extra request headers as one CRLF-separated wide string; length -1 means "NUL-terminated".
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
	// Status code as a number (WINHTTP_QUERY_FLAG_NUMBER).
	DWORD status = 0, size = sizeof(status);
	WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
						WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX);
	resp.status = static_cast<int>(status);

	// Raw headers: first call only obtains the required size in bytes, second call fetches them.
	DWORD hdrLen = 0;
	WinHttpQueryHeaders(request.h, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, nullptr,
						&hdrLen, WINHTTP_NO_HEADER_INDEX);
	if (hdrLen > 0) {
		std::wstring raw(hdrLen / sizeof(wchar_t), L'\0');
		if (WinHttpQueryHeaders(request.h, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, &raw[0],
								&hdrLen, WINHTTP_NO_HEADER_INDEX)) {
			raw.resize(hdrLen / sizeof(wchar_t));
			// ParseHeaderBlock would also parse the status line; keep the numeric value queried above.
			int keep = resp.status;
			ParseHeaderBlock(Narrow(raw), resp);
			resp.status = keep;
		}
	}

	// Read the body: ask how much is available, grow the string, read directly into it. avail == 0
	// means the response is complete.
	for (;;) {
		DWORD avail = 0;   // bytes ready to read without blocking
		if (!WinHttpQueryDataAvailable(request.h, &avail)) { resp.error = "read failed"; return false; }
		if (avail == 0) break;
		size_t old = resp.body.size();   // append position
		resp.body.resize(old + avail);
		DWORD read = 0;
		if (!WinHttpReadData(request.h, &resp.body[old], avail, &read)) { resp.error = "read failed"; return false; }
		resp.body.resize(old + read);   // shrink to the bytes actually read
		if (read == 0) break;
	}
	return true;
}
#endif

} // namespace

// See IotHttp.h - splits an http/https URL into scheme, host, port and target.
bool ParseUrl(const std::string& url, Url& out) {
	size_t p = url.find("://");   // end of the scheme
	if (p == std::string::npos) return false;
	out.scheme = ToLower(url.substr(0, p));
	if (out.scheme != "http" && out.scheme != "https") return false;
	size_t hostStart = p + 3;                                  // first character after "://"
	size_t pathStart = url.find_first_of("/?#", hostStart);    // end of the authority part
	// authority = [userinfo@]host[:port]; userinfo is discarded.
	std::string authority = url.substr(hostStart, pathStart == std::string::npos ? std::string::npos : pathStart - hostStart);
	size_t at = authority.rfind('@');
	if (at != std::string::npos) authority = authority.substr(at + 1);
	out.port = out.scheme == "https" ? 443 : 80;
	// IPv6 literal: "[addr]" or "[addr]:port" (the brackets are stripped from out.host).
	if (!authority.empty() && authority[0] == '[') {
		size_t rb = authority.find(']');
		if (rb == std::string::npos) return false;
		out.host = authority.substr(1, rb - 1);
		if (rb + 1 < authority.size() && authority[rb + 1] == ':') out.port = std::atoi(authority.c_str() + rb + 2);
	} else {
		// Name or IPv4: an optional ":port" suffix.
		size_t colon = authority.rfind(':');
		if (colon != std::string::npos) {
			out.host = authority.substr(0, colon);
			out.port = std::atoi(authority.c_str() + colon + 1);
		} else {
			out.host = authority;
		}
	}
	if (out.host.empty() || out.port <= 0 || out.port > 65535) return false;
	// Target = path + query; the fragment is client-side only, and a bare "?q" becomes "/?q".
	out.target = pathStart == std::string::npos ? "/" : url.substr(pathStart);
	size_t hash = out.target.find('#');
	if (hash != std::string::npos) out.target.resize(hash);
	if (out.target.empty() || out.target[0] != '/') out.target = "/" + out.target;
	return true;
}

// See IotHttp.h - compile-time check for an available TLS backend.
bool HttpsSupported() {
#if defined(_WIN32) || defined(IOT_HAVE_OPENSSL)
	return true;
#else
	return false;
#endif
}

// See IotHttp.h - dispatches to WinHTTP, OpenSSL or plain sockets depending on scheme and platform.
bool Perform(const Request& req, Response& resp) {
	resp = Response();   // clear any previous result
	Url u;
	if (!ParseUrl(req.url, u)) {
		resp.error = "invalid URL: " + req.url;
		return false;
	}
	if (u.scheme == "https") {
#ifdef _WIN32
		return PerformWinHttp(u, req, resp);
#elif defined(IOT_HAVE_OPENSSL)
		// TCP connect, TLS handshake, then the shared HTTP/1.1 code. tls owns s from Open() on.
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
	// Plain http:// on every platform: raw socket, closed when plain goes out of scope.
	sock_t s = ConnectTcp(u.host, u.port, req.timeoutMs, resp.error);
	if (s == IOT_INVALID_SOCK) return false;
	PlainStream plain(s);
	return PerformOverStream(plain, u, req, resp);
}

// See IotHttp.h - percent-encodes everything except unreserved characters.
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

// See IotHttp.h - appends ?action=<name>[&extra] to an endpoint URL.
std::string BuildActionUrl(const std::string& endpoint, const std::string& action, const std::string& extraQuery) {
	std::string url = endpoint;
	size_t hash = url.find('#');
	if (hash != std::string::npos) url.resize(hash);
	url += (url.find('?') == std::string::npos) ? '?' : '&';
	url += "action=" + UrlEncode(action);
	if (!extraQuery.empty()) url += "&" + extraQuery;
	return url;
}

// See IotHttp.h - local source address the OS would use to reach host:port.
std::string LocalAddressTowards(const std::string& host, int port) {
	EnsureNetInit();
	addrinfo hints;
	std::memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_DGRAM;
	addrinfo* res = nullptr;
	if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 || !res) return std::string();
	std::string result;
	// connect() on a UDP socket sends nothing; it only selects a route and binds a local address,
	// which getsockname() then reveals. Only the first resolved address is used.
	sock_t s = socket(res->ai_family, SOCK_DGRAM, 0);
	if (s != IOT_INVALID_SOCK) {
		if (connect(s, res->ai_addr, static_cast<int>(res->ai_addrlen)) == 0) {
			sockaddr_storage ss;   // large enough for IPv4 or IPv6 local address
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
