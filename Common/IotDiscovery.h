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

// Result of pinging one candidate URL (see Ping()).
struct PingInfo {
	bool ok = false;                 // true only if the URL answered as a valid IOT broadcast server
	std::string url;                 // the endpoint URL that was pinged (without ?action=ping)
	std::string server;              // server name reported by the server
	int pollInterval = 5;            // server-recommended poll interval in seconds (>= 1)
	std::vector<std::string> peers;  // other broadcast servers sharing the same database
	std::string error;               // why ok is false (transport error or "not an IOT broadcast server")
};

// Checks whether url answers ?action=ping as an IOT broadcast server.
//   url         : server endpoint, e.g. "http://192.168.1.5/iot/server.php".
//   timeoutMs   : HTTP timeout (see http::Request::timeoutMs).
//   insecureTls : accept invalid certificates for https URLs.
// A valid answer is HTTP 200 with JSON {"ok":true,"service":"iot-broadcast",...}. Never throws; the
// result's ok/error fields describe the outcome. Blocking, thread-safe.
PingInfo Ping(const std::string& url, int timeoutMs, bool insecureTls);

// Tuning knobs for ScanNetwork() and ProbeBootstrap(); also stored in ServerLocator.
struct ScanOptions {
	std::vector<int> ports{ 80, 8080, 8081, 443 };            // 443 is probed with https://
	std::vector<std::string> paths{ "/iot/server.php", "/server.php" };   // script paths tried on each open port
	int connectTimeoutMs = 500;    // TCP port-sweep wait per batch (ms); short because LAN hosts answer fast
	int pingTimeoutMs = 2500;      // HTTP timeout (ms) for each ?action=ping and directory download
	bool insecureTls = false;      // accept invalid certificates on https candidates
	bool scanSubnets = true;                                   // false = only this machine
	size_t maxSubnets = 4;         // max number of private /24 subnets swept (254 hosts each)
	std::vector<std::string> bootstrap = DefaultBootstrap();   // internet rendezvous entries

	// Returns the compiled-in bootstrap list: IOT_BOOTSTRAP_SERVERS split on commas, entries trimmed.
	static std::vector<std::string> DefaultBootstrap();        // from IOT_BOOTSTRAP_SERVERS
};

// Returns the IPv4 addresses of all adapters that are up, excluding loopback (127.x), link-local
// (169.254.x) and 0.0.0.0. May include public addresses. Empty on error.
std::vector<std::string> LocalIPv4Addresses();
// Searches this machine and (if options.scanSubnets) the local private /24 subnets for servers:
// a fast non-blocking TCP sweep of options.ports, then ?action=ping on every open port x path.
// Returns the servers found, one entry per (host, server name), in discovery order. Blocking; can
// take several seconds and briefly opens hundreds of sockets.
std::vector<PingInfo> ScanNetwork(const ScanOptions& options);

// Expands bootstrap entries (URLs, host names, directory files) and returns the servers that answer.
// Uses options.bootstrap, options.ports/paths (for bare host names), pingTimeoutMs and insecureTls.
// Only successful, de-duplicated results are returned. Blocking (network I/O).
std::vector<PingInfo> ProbeBootstrap(const ScanOptions& options);

// Pings many URLs in parallel; results keep the input order.
// Uses up to 16 worker threads; result[i] belongs to urls[i] and includes failures (ok == false).
// Returns when every URL has been tried.
std::vector<PingInfo> PingMany(const std::vector<std::string>& urls, int timeoutMs, bool insecureTls);

// Splits "a, b,,c" into {"a","b","c"}: trims whitespace around items and drops empty items.
std::vector<std::string> SplitList(const std::string& commaSeparated);

// Stateful helper that finds a working broadcast server using the order described at the top of this
// file, and remembers what worked (plus advertised peers) for next time. Not thread-safe: use one
// instance per thread or guard it externally. The caller persists Known() between runs if desired.
class ServerLocator {
public:
	// Callback receiving human-readable progress/diagnostic messages.
	using LogFn = std::function<void(const std::string&)>;

	// Sets the user-configured server URLs, tried first and in the given order.
	void SetConfigured(const std::vector<std::string>& urls) { configured_ = urls; }
	// Replaces the known-server list (e.g. loaded from a cache). Invalid URLs and duplicates are
	// dropped and the list is capped at 16 entries.
	void SetKnown(const std::vector<std::string>& urls);
	// Current known servers, most recently working first; save this to persist discovery results.
	const std::vector<std::string>& Known() const { return known_; }
	// Sets the bootstrap list, ports, paths, timeouts and TLS policy used by Locate().
	void SetScanOptions(const ScanOptions& options) { scan_ = options; }
	// Enables/disables the local network scan (step 4) when all other steps fail.
	void SetAutoScan(bool enabled) { autoScan_ = enabled; }
	// Minimum seconds between two network scans, to avoid flooding the LAN when Locate() is retried.
	void SetMinScanInterval(int seconds) { minScanIntervalSec_ = seconds; }
	// Installs the log callback (may be empty to disable logging).
	void SetLog(LogFn fn) { log_ = std::move(fn); }
	// Lets the next Locate() scan the network even if the minimum scan interval has not elapsed.
	void ForceScanNextTime() { scanned_ = false; }

	// Finds a reachable server. 'avoid' (a server that just failed) is tried last.
	// On success fills out with the server's ping result, moves it to the front of Known(), adds its
	// peers, and returns true. Returns false if nothing answered (or a scan was skipped due to the
	// minimum interval). Blocking: may take from milliseconds to tens of seconds.
	bool Locate(PingInfo& out, const std::string& avoid = std::string());

private:
	// Adds a valid URL to known_: front = true moves/inserts it at the front (most preferred),
	// otherwise it is appended only if not present. Keeps at most 16 entries.
	void Remember(const std::string& url, bool front);
	// Forwards s to the log callback, if any.
	void Log(const std::string& s) const { if (log_) log_(s); }
	// Records a successful server (and its peers) in known_, copies info to out; always returns true.
	bool Accept(const PingInfo& info, PingInfo& out);

	std::vector<std::string> configured_;               // user-configured URLs (SetConfigured)
	std::vector<std::string> known_;                    // remembered servers/peers, best first, max 16
	ScanOptions scan_;                                  // bootstrap list and scan parameters
	bool autoScan_ = true;                              // allow the LAN scan as the last resort
	int minScanIntervalSec_ = 30;                       // throttle between LAN scans (seconds)
	bool scanned_ = false;                              // a scan has run (lastScan_ is valid)
	std::chrono::steady_clock::time_point lastScan_;    // when the last LAN scan started
	LogFn log_;                                         // optional diagnostics callback
};

} // namespace discovery
} // namespace iot
