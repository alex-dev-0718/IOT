// IotDiscovery.cpp - see IotDiscovery.h
#ifdef _WIN32
// Windows select() handles any number of sockets; FD_SETSIZE only sizes fd_set and must precede winsock2.h.
#define FD_SETSIZE 1024
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "iphlpapi.lib")
typedef SOCKET sock_t;
#define IOT_INVALID_SOCK INVALID_SOCKET
#define IOT_CLOSESOCK closesocket
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int sock_t;
#define IOT_INVALID_SOCK (-1)
#define IOT_CLOSESOCK ::close
#endif

#include "IotDiscovery.h"
#include "IotBootstrap.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <set>
#include <thread>

#include "IotHttp.h"
#include "MiniJson.h"

namespace iot {
namespace discovery {

namespace {

void EnsureNetInit() {
#ifdef _WIN32
	static std::once_flag once;
	std::call_once(once, [] {
		WSADATA wsa;
		WSAStartup(MAKEWORD(2, 2), &wsa);
	});
#endif
}

void SetNonBlocking(sock_t s) {
#ifdef _WIN32
	u_long mode = 1;
	ioctlsocket(s, FIONBIO, &mode);
#else
	fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
#endif
}

bool ConnectSucceeded(sock_t s) {
	int err = 0;
	socklen_t len = sizeof(err);
	getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &len);
	return err == 0;
}

struct Probe {
	std::string host;
	int port = 0;
	sock_t s = IOT_INVALID_SOCK;
	bool pending = false;
	bool open = false;
};

// Non-blocking TCP connect sweep; marks probes whose port accepted a connection.
void ProbeBatch(std::vector<Probe>& batch, int timeoutMs) {
	for (auto& p : batch) {
		p.s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (p.s == IOT_INVALID_SOCK) continue;
		SetNonBlocking(p.s);
		sockaddr_in addr;
		std::memset(&addr, 0, sizeof(addr));
		addr.sin_family = AF_INET;
		addr.sin_port = htons(static_cast<unsigned short>(p.port));
		inet_pton(AF_INET, p.host.c_str(), &addr.sin_addr);
		int rc = connect(p.s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
		if (rc == 0) {
			p.open = true;
		} else {
#ifdef _WIN32
			p.pending = WSAGetLastError() == WSAEWOULDBLOCK;
#else
			p.pending = errno == EINPROGRESS;
#endif
		}
	}

	auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
	for (;;) {
		auto now = std::chrono::steady_clock::now();
		if (now >= deadline) break;
		int remaining = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
		size_t pendingCount = 0;
#ifdef _WIN32
		fd_set wfds, efds;
		FD_ZERO(&wfds);
		FD_ZERO(&efds);
		for (auto& p : batch) {
			if (!p.pending) continue;
			FD_SET(p.s, &wfds);
			FD_SET(p.s, &efds);
			++pendingCount;
		}
		if (pendingCount == 0) break;
		timeval tv;
		tv.tv_sec = remaining / 1000;
		tv.tv_usec = (remaining % 1000) * 1000;
		if (select(0, nullptr, &wfds, &efds, &tv) <= 0) break;
		for (auto& p : batch) {
			if (!p.pending) continue;
			if (FD_ISSET(p.s, &wfds)) { p.open = ConnectSucceeded(p.s); p.pending = false; }
			else if (FD_ISSET(p.s, &efds)) { p.pending = false; }
		}
#else
		std::vector<pollfd> fds;
		std::vector<Probe*> owners;
		for (auto& p : batch) {
			if (!p.pending) continue;
			pollfd pfd;
			pfd.fd = p.s;
			pfd.events = POLLOUT;
			pfd.revents = 0;
			fds.push_back(pfd);
			owners.push_back(&p);
			++pendingCount;
		}
		if (pendingCount == 0) break;
		if (poll(fds.data(), static_cast<nfds_t>(fds.size()), remaining) <= 0) break;
		for (size_t i = 0; i < fds.size(); ++i) {
			if (fds[i].revents == 0) continue;
			owners[i]->open = (fds[i].revents & POLLOUT) && ConnectSucceeded(owners[i]->s);
			owners[i]->pending = false;
		}
#endif
	}
	for (auto& p : batch) {
		if (p.s != IOT_INVALID_SOCK) IOT_CLOSESOCK(p.s);
		p.s = IOT_INVALID_SOCK;
	}
}

// RFC 1918 private ranges only: never sweep public address space.
bool IsPrivateIPv4(const std::string& ip) {
    in_addr a;
    if (inet_pton(AF_INET, ip.c_str(), &a) != 1) return false;
    unsigned long v = ntohl(a.s_addr);
    return (v >> 24) == 10 ||
           (v >> 20) == ((172u << 4) | 1u) ||
           (v >> 16) == ((192u << 8) | 168u);
}

std::string MakeUrl(const std::string& host, int port, const std::string& path) {
	bool https = port == 443;
	std::string url = https ? "https://" : "http://";
	url += host;
	if (!((https && port == 443) || (!https && port == 80))) url += ":" + std::to_string(port);
	return url + path;
}

// Keeps successful pings, one URL per (host, server name), preserving order.
std::vector<PingInfo> Dedupe(std::vector<PingInfo> results) {
	std::vector<PingInfo> found;
	std::set<std::string> keys;
	for (auto& r : results) {
		if (!r.ok) continue;
		iot::http::Url u;
		iot::http::ParseUrl(r.url, u);
		if (keys.insert(u.host + "|" + r.server).second) found.push_back(std::move(r));
	}
	return found;
}

} // namespace

PingInfo Ping(const std::string& url, int timeoutMs, bool insecureTls) {
	PingInfo info;
	info.url = url;
	iot::http::Request req;
	req.url = iot::http::BuildActionUrl(url, "ping");
	req.timeoutMs = timeoutMs;
	req.insecureTls = insecureTls;
	iot::http::Response resp;
	if (!iot::http::Perform(req, resp)) {
		info.error = resp.error;
		return info;
	}
	mj::Value v;
	if (resp.status != 200 || !mj::Value::parse(resp.body, v) || !v["ok"].asBool() ||
		v["service"].asString() != "iot-broadcast") {
		info.error = "not an IOT broadcast server (HTTP " + std::to_string(resp.status) + ")";
		return info;
	}
	info.ok = true;
	info.server = v["server"].asString();
	info.pollInterval = static_cast<int>(std::max<long long>(1, v["poll_interval"].asInt(5)));
	for (const auto& p : v["peers"].items()) {
		std::string peer = p.asString();
		if (!peer.empty()) info.peers.push_back(peer);
	}
	return info;
}

std::vector<std::string> LocalIPv4Addresses() {
	EnsureNetInit();
	std::vector<std::string> out;
#ifdef _WIN32
	ULONG size = 16 * 1024;
	std::vector<unsigned char> buf(size);
	ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
	ULONG rc = GetAdaptersAddresses(AF_INET, flags, nullptr, reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()), &size);
	if (rc == ERROR_BUFFER_OVERFLOW) {
		buf.resize(size);
		rc = GetAdaptersAddresses(AF_INET, flags, nullptr, reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()), &size);
	}
	if (rc != NO_ERROR) return out;
	for (auto* a = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()); a; a = a->Next) {
		if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
		for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
			if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET) continue;
			char ip[INET_ADDRSTRLEN] = { 0 };
			inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr)->sin_addr, ip, sizeof(ip));
			out.push_back(ip);
		}
	}
#else
	ifaddrs* list = nullptr;
	if (getifaddrs(&list) != 0) return out;
	for (ifaddrs* i = list; i; i = i->ifa_next) {
		if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
		if (!(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK)) continue;
		char ip[INET_ADDRSTRLEN] = { 0 };
		inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(i->ifa_addr)->sin_addr, ip, sizeof(ip));
		out.push_back(ip);
	}
	freeifaddrs(list);
#endif
	out.erase(std::remove_if(out.begin(), out.end(), [](const std::string& ip) {
		return ip.rfind("127.", 0) == 0 || ip.rfind("169.254.", 0) == 0 || ip == "0.0.0.0";
	}), out.end());
	return out;
}

std::vector<PingInfo> ScanNetwork(const ScanOptions& opt) {
	EnsureNetInit();
	// hosts: this machine first, then each local /24
	std::vector<std::string> hosts{ "127.0.0.1" };
	std::set<std::string> seen{ "127.0.0.1" };
	if (opt.scanSubnets) {
		std::set<std::string> prefixes;
		for (const auto& ip : LocalIPv4Addresses()) {
			if (!IsPrivateIPv4(ip)) {             // public address: probe only this machine's own IP
				if (seen.insert(ip).second) hosts.push_back(ip);
				continue;
			}
			std::string prefix = ip.substr(0, ip.rfind('.') + 1);
			if (prefixes.size() >= opt.maxSubnets || !prefixes.insert(prefix).second) continue;
			if (seen.insert(ip).second) hosts.push_back(ip);   // own address early
			for (int x = 1; x <= 254; ++x) {
				std::string h = prefix + std::to_string(x);
				if (seen.insert(h).second) hosts.push_back(h);
			}
		}
	}

	// 1) fast TCP port sweep
	std::vector<Probe> probes;
	for (const auto& h : hosts)
		for (int port : opt.ports) {
			Probe p;
			p.host = h;
			p.port = port;
			probes.push_back(p);
		}
#ifdef _WIN32
	const size_t batchSize = 512;
#else
	const size_t batchSize = 200;   // stay well below default open-file limits (macOS: 256)
#endif
	std::vector<std::pair<std::string, int>> open;
	for (size_t i = 0; i < probes.size(); i += batchSize) {
		std::vector<Probe> batch(probes.begin() + i, probes.begin() + std::min(probes.size(), i + batchSize));
		ProbeBatch(batch, opt.connectTimeoutMs);
		for (const auto& p : batch)
			if (p.open) open.emplace_back(p.host, p.port);
	}

	// 2) verify candidates with HTTP ?action=ping (parallel)
	std::vector<std::string> urls;
	for (const auto& hp : open)
		for (const auto& path : opt.paths) urls.push_back(MakeUrl(hp.first, hp.second, path));
	return Dedupe(PingMany(urls, opt.pingTimeoutMs, opt.insecureTls));
}

std::vector<PingInfo> PingMany(const std::vector<std::string>& urls, int timeoutMs, bool insecureTls) {
	std::vector<PingInfo> results(urls.size());
	std::atomic<size_t> next{ 0 };
	std::vector<std::thread> workers;
	size_t threads = std::min<size_t>(16, urls.size());
	for (size_t t = 0; t < threads; ++t) {
		workers.emplace_back([&] {
			for (size_t i = next++; i < urls.size(); i = next++)
				results[i] = Ping(urls[i], timeoutMs, insecureTls);
		});
	}
	for (auto& w : workers) w.join();
	return results;
}

std::vector<std::string> SplitList(const std::string& s) {
	std::vector<std::string> out;
	size_t pos = 0;
	while (pos <= s.size()) {
		size_t comma = s.find(',', pos);
		std::string item = s.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
		size_t b = item.find_first_not_of(" \t\r\n"), e = item.find_last_not_of(" \t\r\n");
		if (b != std::string::npos) out.push_back(item.substr(b, e - b + 1));
		if (comma == std::string::npos) break;
		pos = comma + 1;
	}
	return out;
}

std::vector<std::string> ScanOptions::DefaultBootstrap() {
	return SplitList(IOT_BOOTSTRAP_SERVERS);
}

// Reads a directory file: {"servers":["url", ...]} served as JSON from any web server.
static std::vector<std::string> ReadDirectory(const std::string& url, int timeoutMs, bool insecureTls) {
	std::vector<std::string> out;
	iot::http::Request req;
	req.url = url;
	req.timeoutMs = timeoutMs;
	req.insecureTls = insecureTls;
	iot::http::Response resp;
	mj::Value v;
	if (iot::http::Perform(req, resp) && resp.status == 200 && mj::Value::parse(resp.body, v))
		for (const auto& s : v["servers"].items())
			if (s.isString() && !s.asString().empty()) out.push_back(s.asString());
	return out;
}

std::vector<PingInfo> ProbeBootstrap(const ScanOptions& opt) {
	std::vector<std::string> urls, directUrls;
	for (const auto& entry : opt.bootstrap) {
		if (entry.find("://") != std::string::npos) {          // server URL or directory file URL
			urls.push_back(entry);
			directUrls.push_back(entry);
			continue;
		}
		std::string host = entry;                                // host name / IP, optional :port
		int port = 0;
		size_t colon = host.rfind(':');
		if (colon != std::string::npos && host.find(':') == colon) {
			port = std::atoi(host.c_str() + colon + 1);
			host.resize(colon);
		}
		std::vector<int> ports = port > 0 ? std::vector<int>{ port } : opt.ports;
		for (int p : ports)
			for (const auto& path : opt.paths) urls.push_back(MakeUrl(host, p, path));
	}
	std::vector<PingInfo> results = PingMany(urls, opt.pingTimeoutMs, opt.insecureTls);

	// URLs that are not servers may be directory files listing servers
	std::vector<std::string> listed;
	for (size_t i = 0; i < results.size(); ++i) {
		if (results[i].ok || std::find(directUrls.begin(), directUrls.end(), urls[i]) == directUrls.end()) continue;
		for (const auto& s : ReadDirectory(urls[i], opt.pingTimeoutMs, opt.insecureTls))
			if (std::find(urls.begin(), urls.end(), s) == urls.end() && std::find(listed.begin(), listed.end(), s) == listed.end())
				listed.push_back(s);
	}
	if (!listed.empty()) {
		std::vector<PingInfo> more = PingMany(listed, opt.pingTimeoutMs, opt.insecureTls);
		results.insert(results.end(), more.begin(), more.end());
	}
	return Dedupe(std::move(results));
}

void ServerLocator::SetKnown(const std::vector<std::string>& urls) {
	known_.clear();
	for (const auto& u : urls) Remember(u, false);
}

void ServerLocator::Remember(const std::string& url, bool front) {
	iot::http::Url parsed;
	if (url.empty() || !iot::http::ParseUrl(url, parsed)) return;
	auto it = std::find(known_.begin(), known_.end(), url);
	if (it != known_.end()) {
		if (!front) return;
		known_.erase(it);
	}
	if (front) known_.insert(known_.begin(), url);
	else known_.push_back(url);
	if (known_.size() > 16) known_.resize(16);
}

bool ServerLocator::Accept(const PingInfo& info, PingInfo& out) {
	Remember(info.url, true);
	for (const auto& p : info.peers) Remember(p, false);
	out = info;
	return true;
}

bool ServerLocator::Locate(PingInfo& out, const std::string& avoid) {
	std::vector<std::string> candidates;
	for (const auto* list : { &configured_, &known_ })
		for (const auto& u : *list)
			if (u != avoid && std::find(candidates.begin(), candidates.end(), u) == candidates.end())
				candidates.push_back(u);
	if (!avoid.empty()) candidates.push_back(avoid);

	for (const auto& url : candidates) {
		PingInfo info = Ping(url, 2500, scan_.insecureTls);
		if (info.ok) return Accept(info, out);
		Log("server not available: " + url + " (" + info.error + ")");
	}

	if (!scan_.bootstrap.empty()) {
		Log("checking internet bootstrap servers (" + std::to_string(scan_.bootstrap.size()) + " entries)...");
		std::vector<PingInfo> found = ProbeBootstrap(scan_);
		if (!found.empty()) {
			for (const auto& f : found) {
				Remember(f.url, false);
				for (const auto& p : f.peers) Remember(p, false);
			}
			Log("bootstrap found " + std::to_string(found.size()) + " server(s), first: " + found.front().url);
			for (const auto& f : found)
				if (f.url != avoid) return Accept(f, out);
			return Accept(found.front(), out);
		}
	}

	if (!autoScan_) return false;
	auto now = std::chrono::steady_clock::now();
	if (scanned_ && now - lastScan_ < std::chrono::seconds(minScanIntervalSec_)) return false;
	scanned_ = true;
	lastScan_ = now;
	Log(scan_.scanSubnets ? "scanning this machine and the local network for broadcast servers..."
						  : "scanning this machine for broadcast servers...");
	std::vector<PingInfo> found = ScanNetwork(scan_);
	if (found.empty()) {
		Log("no broadcast server found by network scan");
		return false;
	}
	std::string list;
	for (const auto& f : found) {
		list += "\n  " + f.url + " (" + f.server + ")";
		Remember(f.url, false);
		for (const auto& p : f.peers) Remember(p, false);
	}
	Log("found " + std::to_string(found.size()) + " broadcast server(s):" + list);
	for (const auto& f : found)
		if (f.url != avoid) return Accept(f, out);
	return Accept(found.front(), out);
}

} // namespace discovery
} // namespace iot
