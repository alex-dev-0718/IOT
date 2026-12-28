// IotDiscovery.h - automatic broadcast-server discovery over HTTP/HTTPS (no configuration required).
//
// Order used by ServerLocator::Locate():
//   1. configured URLs (optional)
//   2. known servers: last working server + peers advertised by servers (cached by the caller)
//   3. internet bootstrap: well-known URLs / DNS names / directory files (see IotBootstrap.h)
//   4. network scan: this machine + local private (RFC 1918) IPv4 /24 subnets, common ports and paths,
//      verified with ?action=ping. Public adapter addresses are probed only on the machine's own IP.
#pragma once

#include <chrono>
#include <functional>
#include <string>
#include <vector>

namespace iot {
namespace discovery {

struct PingInfo {
	bool ok = false;
	std::string url;
	std::string server;              // server name reported by the server
	int pollInterval = 5;
	std::vector<std::string> peers;  // other broadcast servers sharing the same database
	std::string error;
};

// Checks whether url answers ?action=ping as an IOT broadcast server.
PingInfo Ping(const std::string& url, int timeoutMs, bool insecureTls);

struct ScanOptions {
	std::vector<int> ports{ 80, 8080, 8081, 443 };            // 443 is probed with https://
	std::vector<std::string> paths{ "/iot/server.php", "/server.php" };
	int connectTimeoutMs = 500;
	int pingTimeoutMs = 2500;
	bool insecureTls = false;
	bool scanSubnets = true;                                   // false = only this machine
	size_t maxSubnets = 4;
	std::vector<std::string> bootstrap = DefaultBootstrap();   // internet rendezvous entries

	static std::vector<std::string> DefaultBootstrap();        // from IOT_BOOTSTRAP_SERVERS
};

std::vector<std::string> LocalIPv4Addresses();
std::vector<PingInfo> ScanNetwork(const ScanOptions& options);

// Expands bootstrap entries (URLs, host names, directory files) and returns the servers that answer.
std::vector<PingInfo> ProbeBootstrap(const ScanOptions& options);

// Pings many URLs in parallel; results keep the input order.
std::vector<PingInfo> PingMany(const std::vector<std::string>& urls, int timeoutMs, bool insecureTls);

std::vector<std::string> SplitList(const std::string& commaSeparated);

class ServerLocator {
public:
	using LogFn = std::function<void(const std::string&)>;

	void SetConfigured(const std::vector<std::string>& urls) { configured_ = urls; }
	void SetKnown(const std::vector<std::string>& urls);
	const std::vector<std::string>& Known() const { return known_; }
	void SetScanOptions(const ScanOptions& options) { scan_ = options; }
	void SetAutoScan(bool enabled) { autoScan_ = enabled; }
	void SetMinScanInterval(int seconds) { minScanIntervalSec_ = seconds; }
	void SetLog(LogFn fn) { log_ = std::move(fn); }
	void ForceScanNextTime() { scanned_ = false; }

	// Finds a reachable server. 'avoid' (a server that just failed) is tried last.
	bool Locate(PingInfo& out, const std::string& avoid = std::string());

private:
	void Remember(const std::string& url, bool front);
	void Log(const std::string& s) const { if (log_) log_(s); }
	bool Accept(const PingInfo& info, PingInfo& out);

	std::vector<std::string> configured_;
	std::vector<std::string> known_;
	ScanOptions scan_;
	bool autoScan_ = true;
	int minScanIntervalSec_ = 30;
	bool scanned_ = false;
	std::chrono::steady_clock::time_point lastScan_;
	LogFn log_;
};

} // namespace discovery
} // namespace iot
