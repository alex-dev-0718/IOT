// IOT Client.cpp : cross-platform IoT device simulator.
//
// Finds a reachable broadcast server, sends heartbeats (status, IP, tag, firmware, voltage, current),
// executes manager commands (firmware upgrade with progress reporting, uninstall, plugin install/remove),
// streams a simulated device console to the manager and keeps all device data inside its own
// executable (EmbeddedStore) - no data files are written.

#include "IOT Client.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <mutex>
#include <fstream>
#include <iostream>
#include <random>
#include <sstream>
#include <thread>

#include "../Common/IotBinary.h"
#include "../Common/IotHttp.h"
#include <filesystem>

// Global stop flag; set by the signal handler, polled by every loop and long operation.
std::atomic<bool> IotDevice::s_stop{ false };

// File-local helpers (configuration parsing, logging, console buffer).
namespace {

// Returns the compile-time OS name ("windows", "macos", "linux" or "unknown"), used in the start-up log.
const char* PlatformName() {
#if defined(_WIN32)
	return "windows";
#elif defined(__APPLE__)
	return "macos";
#elif defined(__linux__)
	return "linux";
#else
	return "unknown";
#endif
}

// Simulated device console: every printed line is kept (last 500) so a manager can view it remotely.
// Each line gets an increasing sequence number so readers can ask for "lines after N".
// Thread-safe: written by the main thread (Log) and read by the console thread.
class ConsoleBuffer {
public:
	// Appends a line with the next sequence number; drops the oldest line beyond 500.
	void Add(const std::string& line) {
		std::lock_guard<std::mutex> lock(m_);
		lines_.emplace_back(++seq_, line);
		if (lines_.size() > 500) lines_.pop_front();
	}
	// Returns lines with a sequence number greater than 'last' (at most 'max', oldest first) and advances
	// 'last' to the sequence number of the last returned line, so the caller can continue from there.
	std::vector<std::string> Since(uint64_t& last, size_t max = 200) {
		std::lock_guard<std::mutex> lock(m_);
		std::vector<std::string> out;
		for (const auto& l : lines_) {
			if (l.first <= last) continue;
			if (out.size() >= max) break;
			out.push_back(l.second);
			last = l.first;
		}
		return out;
	}
	// Returns the last 'n' stored lines (fewer if the buffer holds less), oldest first.
	std::vector<std::string> Tail(size_t n) {
		std::lock_guard<std::mutex> lock(m_);
		std::vector<std::string> out;
		size_t start = lines_.size() > n ? lines_.size() - n : 0;
		for (size_t i = start; i < lines_.size(); ++i) out.push_back(lines_[i].second);
		return out;
	}
	// Returns the sequence number of the newest line ever added (0 = nothing printed yet).
	uint64_t Latest() {
		std::lock_guard<std::mutex> lock(m_);
		return seq_;
	}
private:
	std::mutex m_;                                           // guards lines_ and seq_
	std::deque<std::pair<uint64_t, std::string>> lines_;     // (sequence number, text), oldest first, max 500 entries
	uint64_t seq_ = 0;                                       // sequence number of the last added line
};

// Returns the process-wide console buffer (function-local static, created on first use).
ConsoleBuffer& Console() {
	static ConsoleBuffer buffer;
	return buffer;
}

// Prints a line to stdout (flushed immediately) and records it in the console buffer for the manager.
void ConsolePrint(const std::string& text) {
	std::printf("%s\n", text.c_str());
	std::fflush(stdout);
	Console().Add(text);
}

// printf-style logging: prefixes the message with the local time "[HH:MM:SS] " and prints it via
// ConsolePrint. Messages longer than the 2 KB line buffer are truncated.
void Log(const char* fmt, ...) {
	std::time_t now = std::time(nullptr);
	std::tm tmv{};                                           // broken-down local time (thread-safe *_s / *_r variants)
#ifdef _WIN32
	localtime_s(&tmv, &now);
#else
	localtime_r(&now, &tmv);
#endif
	char line[2048];                                         // timestamp + formatted message
	size_t n = std::strftime(line, sizeof(line), "[%H:%M:%S] ", &tmv);
	va_list ap;
	va_start(ap, fmt);
	std::vsnprintf(line + n, sizeof(line) - n, fmt, ap);
	va_end(ap);
	ConsolePrint(line);
}

// Formats a duration in seconds as "<days>d HH:MM:SS" (used by the console uptime/status commands).
std::string FormatDuration(long long seconds) {
	char buf[64];
	std::snprintf(buf, sizeof(buf), "%lldd %02lld:%02lld:%02lld", seconds / 86400, (seconds / 3600) % 24, (seconds / 60) % 60, seconds % 60);
	return buf;
}

// Returns 's' without leading/trailing spaces, tabs, CR and LF (empty string if only whitespace).
std::string Trim(const std::string& s) {
	size_t b = s.find_first_not_of(" \t\r\n");
	if (b == std::string::npos) return std::string();
	size_t e = s.find_last_not_of(" \t\r\n");
	return s.substr(b, e - b + 1);
}

// Reads a simple "key = value" text file (client.conf, old state files). Blank lines, lines starting with
// '#' or ';' and lines without '=' are skipped; keys and values are trimmed. Returns pairs in file order;
// an unreadable file simply yields an empty list.
std::vector<std::pair<std::string, std::string>> ReadKeyValueFile(const std::string& path) {
	std::vector<std::pair<std::string, std::string>> out;
	std::ifstream in(path);
	std::string line;
	while (std::getline(in, line)) {
		line = Trim(line);
		if (line.empty() || line[0] == '#' || line[0] == ';') continue;
		size_t eq = line.find('=');
		if (eq == std::string::npos) continue;
		out.emplace_back(Trim(line.substr(0, eq)), Trim(line.substr(eq + 1)));
	}
	return out;
}

// Splits a comma separated 'value' and appends each trimmed, non-empty item to 'list'.
// Despite the name it is used for any comma list (servers, ports, paths, bootstrap entries).
void AddServers(std::vector<std::string>& list, const std::string& value) {
	std::stringstream ss(value);
	std::string item;
	while (std::getline(ss, item, ',')) {
		item = Trim(item);
		if (!item.empty()) list.push_back(item);
	}
}

// Generates a random device id "DEV-" + 12 hex digits. The generator is seeded from random_device mixed
// with the clock so that copies started at the same moment still get different ids.
std::string NewDeviceId() {
	std::random_device rd;
	std::mt19937_64 gen((static_cast<uint64_t>(rd()) << 32) ^ rd() ^
						static_cast<uint64_t>(std::chrono::high_resolution_clock::now().time_since_epoch().count()));
	static const char* hex = "0123456789ABCDEF";            // digit lookup table
	std::string id = "DEV-";
	uint64_t v = gen();                                      // 64 random bits; 12 nibbles are used
	for (int i = 0; i < 12; ++i) {
		id += hex[v & 15];
		v >>= 4;
	}
	return id;
}

// SIGINT/SIGTERM handler: requests a clean shutdown (only sets an atomic flag).
void OnSignal(int) { IotDevice::RequestStop(); }

// Prints the command-line help to stdout.
void PrintUsage() {
	std::printf(
		"IOT Client - IoT device simulator\n\n"
		"Usage: iot_client [options]\n"
		"  --config <file>    key=value config file (default: client.conf if present)\n"
		"  --server <url>     optional preferred server endpoint, repeatable (e.g. http://host/server.php)\n"
		"                     servers are found automatically when none is given or none answers\n"
		"  --bootstrap <list> internet bootstrap entries (URLs, host names, directory files), comma separated\n"
		"  --no-bootstrap     do not use internet bootstrap servers\n"
		"  --no-scan          disable the automatic network scan\n"
		"  --local-scan-only  automatic scan checks only this machine (no subnet sweep)\n"
		"  --key <key>        device API key\n"
		"  --tag <text>       initial tag\n"
		"  --firmware <ver>   initial firmware version (default 1.0.0)\n"
		"  --insecure         accept self-signed HTTPS certificates\n"
		"  --clone <file>     write a new device (this program without data) to <file> and exit\n"
		"  --factory-reset    erase the data embedded in this executable and exit\n"
		"  --info             show the data embedded in this executable and exit\n"
		"  --import-state <f> migrate an old state file (and its plugins/firmware) into the executable\n"
		"  --help\n\n"
		"Config keys: servers (comma separated), key, tag, firmware, insecure, timeout_ms,\n"
		"             auto_scan (1/0), scan_subnet (1/0), scan_ports (e.g. 80,8080), scan_paths (e.g. /iot/server.php),\n"
		"             bootstrap (comma separated; empty = none)\n\n"
		"The device keeps all its data (identity, firmware, parameters, plugins) inside this executable;\n"
		"no data files are written. One executable = one device: copy it (or use --clone) for more devices.\n");
}

// Applies one config-file entry (key 'k', value 'v') to 'cfg'. Boolean keys accept 1/true/yes (anything
// else = false); timeout_ms is clamped to at least 1000; list keys replace the previous list.
// Unknown keys are silently ignored.
void ApplyConfigKey(ClientConfig& cfg, const std::string& k, const std::string& v) {
	if (k == "servers" || k == "server") AddServers(cfg.servers, v);
	else if (k == "key") cfg.deviceKey = v;
	else if (k == "tag") cfg.tag = v;
	else if (k == "firmware") cfg.firmware = v;
	else if (k == "insecure") cfg.insecureTls = (v == "1" || v == "true" || v == "yes");
	else if (k == "timeout_ms") cfg.timeoutMs = std::max(1000, std::atoi(v.c_str()));
	else if (k == "auto_scan") cfg.autoScan = (v == "1" || v == "true" || v == "yes");
	else if (k == "scan_subnet") cfg.scanSubnet = (v == "1" || v == "true" || v == "yes");
	else if (k == "scan_ports") {
		std::vector<std::string> items;                      // port numbers as text; non-positive/invalid ones are dropped
		AddServers(items, v);
		cfg.scanPorts.clear();
		for (const auto& p : items) if (std::atoi(p.c_str()) > 0) cfg.scanPorts.push_back(std::atoi(p.c_str()));
	}
	else if (k == "scan_paths") { cfg.scanPaths.clear(); AddServers(cfg.scanPaths, v); }
	else if (k == "bootstrap") { cfg.bootstrapOverride = true; cfg.bootstrap.clear(); AddServers(cfg.bootstrap, v); }
}

} // namespace

// CRC-32 of 'data' (see header). The 256-entry lookup table is built lazily on the first call
// (not synchronized - first call happens on the main thread).
uint32_t Crc32(const std::string& data) {
	static uint32_t table[256];                              // per-byte CRC lookup table
	static bool init = false;                                // true once 'table' is filled
	if (!init) {
		for (uint32_t i = 0; i < 256; ++i) {
			uint32_t c = i;
			for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
			table[i] = c;
		}
		init = true;
	}
	uint32_t crc = 0xFFFFFFFFu;
	for (unsigned char b : data) crc = table[(crc ^ b) & 0xFF] ^ (crc >> 8);
	return crc ^ 0xFFFFFFFFu;
}

// Constructor: stores config/args and configures the ServerLocator from the config (see header).
IotDevice::IotDevice(ClientConfig cfg, std::vector<std::string> args) : cfg_(std::move(cfg)), args_(std::move(args)) {
	// Start from the locator's defaults and override only what the config specifies.
	iot::discovery::ScanOptions scan;
	if (!cfg_.scanPorts.empty()) scan.ports = cfg_.scanPorts;
	if (!cfg_.scanPaths.empty()) scan.paths = cfg_.scanPaths;
	scan.scanSubnets = cfg_.scanSubnet;
	scan.insecureTls = cfg_.insecureTls;
	if (cfg_.bootstrapOverride) scan.bootstrap = cfg_.bootstrap;
	bootstrapCount_ = scan.bootstrap.size();
	locator_.SetScanOptions(scan);
	locator_.SetAutoScan(cfg_.autoScan);
	locator_.SetConfigured(cfg_.servers);
	locator_.SetLog([](const std::string& s) { Log("%s", s.c_str()); });   // route discovery messages to the device log
}

// Loads the embedded data into state_, optionally imports an old state file, fills in defaults (see header).
bool IotDevice::LoadState() {
	std::string err;
	if (!store_.Load(err)) {
		std::fprintf(stderr, "%s\n", err.c_str());
		return false;
	}
	const mj::Value& s = store_.state;                       // JSON state object read from the executable (empty for a new device)
	state_.deviceId = s["device_id"].asString();
	state_.tag = s["tag"].asString();
	state_.firmware = s["firmware"].asString();
	state_.paramsJson = s["params"].isObject() ? s["params"].dump() : "{}";
	for (const auto& k : s["known_servers"].items()) state_.knownServers.push_back(k.asString());
	// Plugin metadata lives in the JSON state, the plugin binaries in separate "plugin:<name>" blobs;
	// entries whose name or image is missing are dropped.
	for (const auto& p : s["plugins"].items()) {
		PluginRecord r{ p["name"].asString(), p["version"].asString(), store_.blobs["plugin:" + p["name"].asString()] };
		if (!r.name.empty() && !r.image.empty()) state_.plugins.push_back(r);
	}
	// One-time migration (--import-state): overwrites the values just loaded with the old file's content.
	if (!cfg_.importState.empty() && !ImportState(cfg_.importState, err)) {
		std::fprintf(stderr, "import failed: %s\n", err.c_str());
		return false;
	}
	locator_.SetKnown(state_.knownServers);
	// First start (or after a factory reset): create identity and defaults, then persist them once.
	bool changed = false;                                    // true if a default was filled in and must be saved
	if (state_.deviceId.empty()) { state_.deviceId = NewDeviceId(); changed = true; }
	if (state_.firmware.empty()) { state_.firmware = cfg_.firmware; changed = true; }
	if (state_.tag.empty() && !cfg_.tag.empty()) { state_.tag = cfg_.tag; changed = true; }
	return !changed || SaveState();
}

// Copies the device state into the embedded store (without writing the executable).
// Other keys of store_.state ("flash", "pending_report") are left untouched.
void IotDevice::FillStore() {
	mj::Value& s = store_.state;                             // JSON state written into the executable
	s["device_id"] = state_.deviceId;
	s["tag"] = state_.tag;
	s["firmware"] = state_.firmware;
	mj::Value params;                                        // parsed paramsJson; stored as an object (empty object if invalid)
	s["params"] = mj::Value::parse(state_.paramsJson, params) && params.isObject() ? params : mj::Value::MakeObject();
	mj::Value known = mj::Value::MakeArray();
	for (const auto& k : state_.knownServers) known.push(k);
	s["known_servers"] = known;
	mj::Value plugins = mj::Value::MakeArray();              // [{name, version}] metadata of installed plugins
	// Drop all old "plugin:*" blobs first so removed plugins disappear, then re-add the current ones.
	for (auto it = store_.blobs.begin(); it != store_.blobs.end();)
		it = it->first.rfind("plugin:", 0) == 0 ? store_.blobs.erase(it) : std::next(it);
	for (const auto& r : state_.plugins) {
		mj::Value p = mj::Value::MakeObject();
		p["name"] = r.name;
		p["version"] = r.version;
		plugins.push(p);
		store_.blobs["plugin:" + r.name] = r.image;
	}
	s["plugins"] = plugins;
}

// Writes all device data into the executable (no data files on disk). Returns false and logs on failure.
bool IotDevice::SaveState() {
	FillStore();
	std::string err;
	if (!store_.Save(err)) {
		Log("cannot save embedded data: %s", err.c_str());
		return false;
	}
	return true;
}

// Migrates an old-style state file (+ its .plugins folder and .firmware.bin) and deletes them (see header).
bool IotDevice::ImportState(const std::string& file, std::string& err) {
	namespace fs = std::filesystem;
	std::error_code exists;                                  // ignored; a stat error counts as "not found"
	if (!fs::exists(fs::u8path(file), exists)) {
		std::printf("--import-state: %s not found (already imported?) - using the embedded data\n", file.c_str());
		return true;
	}
	auto kvs = ReadKeyValueFile(file);                       // old state as key=value pairs
	if (kvs.empty()) { err = "cannot read " + file; return false; }
	// The old file is authoritative: replace (not merge) plugin and known-server lists.
	state_.plugins.clear();
	state_.knownServers.clear();
	for (const auto& kv : kvs) {
		if (kv.first == "device_id") state_.deviceId = kv.second;
		else if (kv.first == "tag") state_.tag = kv.second;
		else if (kv.first == "firmware") state_.firmware = kv.second;
		else if (kv.first == "known_servers") AddServers(state_.knownServers, kv.second);
		else if (kv.first == "params") { mj::Value p; if (mj::Value::parse(kv.second, p) && p.isObject()) state_.paramsJson = p.dump(); }
		else if (kv.first == "plugins") {
			// Format: "name|version|file;name|version|file;..." - the files live in "<state file>.plugins/".
			// Plugins with an invalid name or an empty/missing image file are skipped.
			std::stringstream entries(kv.second);
			std::string entry;
			while (std::getline(entries, entry, ';')) {
				std::stringstream fields(entry);
				std::string name, version, pfile;
				std::getline(fields, name, '|');
				std::getline(fields, version, '|');
				std::getline(fields, pfile, '|');
				std::ifstream in(fs::u8path(file + ".plugins") / pfile, std::ios::binary);
				std::ostringstream image;
				image << in.rdbuf();
				if (PluginHost::ValidName(name) && !image.str().empty()) state_.plugins.push_back({ name, version, image.str() });
			}
		}
	}
	// An old firmware image becomes flash bank A (active) with its version/size/CRC metadata.
	std::ifstream fwIn(fs::u8path(file + ".firmware.bin"), std::ios::binary);
	if (fwIn) {
		std::ostringstream fw;
		fw << fwIn.rdbuf();
		store_.blobs["fw:A"] = fw.str();
		mj::Value bank = mj::Value::MakeObject();
		bank["version"] = state_.firmware;
		bank["size"] = static_cast<long long>(fw.str().size());
		bank["crc32"] = static_cast<long long>(Crc32(fw.str()));
		store_.state["flash"]["active"] = "A";
		store_.state["flash"]["banks"]["A"] = bank;
	}
	fwIn.close();                                            // must be closed before the file can be deleted (Windows)
	// Delete the old files only after the data is safely inside the executable.
	if (!SaveState()) { err = "cannot write embedded data"; return false; }
	std::error_code ec;                                      // removal errors are ignored
	fs::remove(fs::u8path(file), ec);
	fs::remove(fs::u8path(file + ".firmware.bin"), ec);
	fs::remove_all(fs::u8path(file + ".plugins"), ec);
	std::printf("imported %s (device %s, %zu plugin(s)) into the executable and removed the old files\n",
		file.c_str(), state_.deviceId.c_str(), state_.plugins.size());
	return true;
}

// Lists the firmware upgrade methods supported on this platform (reported in heartbeats).
// 'executable' = true means the firmware image must be a client executable that replaces this program.
mj::Value IotDevice::UpgradeMethods() {
	mj::Value arr = mj::Value::MakeArray();
	// Appends one method entry {id, name, executable} to 'arr'.
	auto add = [&](const char* id, const char* name, bool executable) {
		mj::Value m = mj::Value::MakeObject();
		m["id"] = id;
		m["name"] = name;
		m["executable"] = executable;
		arr.push(m);
	};
	add("flash", "Flash image (single bank, overwrite)", false);
	add("ab", "A/B dual bank (write inactive bank, self-test, switch; previous image kept)", false);
#ifdef _WIN32
	add("exe-swap", "Replace client executable (rename running image, relaunch new process)", true);
#else
	add("exec-replace", "Replace client executable (atomic rename, exec in place)", true);
#endif
	return arr;
}

// Interruptible sleep (100 ms steps, stops early on s_stop).
void IotDevice::SleepSeconds(int seconds) const {
	for (int i = 0; i < seconds * 10 && !s_stop; ++i)
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
}

// Simulated voltage (V) / current (A) readings (see header).
void IotDevice::SampleSensors(double& voltage, double& current) const {
	static std::mt19937 gen{ std::random_device{}() };       // noise generator, seeded once per process
	std::normal_distribution<double> noise(0.0, 1.0);        // standard normal noise, scaled per signal below
	// Time in seconds drives slow sine waves (30 s period scale for voltage, 7 s for current).
	double t = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
	voltage = 12.0 + 0.25 * std::sin(t / 30.0) + 0.03 * noise(gen);
	current = 0.32 + 0.05 * std::sin(t / 7.0) + 0.01 * noise(gen) + (busy_ ? 0.18 : 0.0);
	voltage = std::round(voltage * 1000.0) / 1000.0;
	current = std::round(current * 1000.0) / 1000.0;
}

// One authenticated HTTP request to the current server (see header).
bool IotDevice::Api(const std::string& method, const std::string& action, const std::string& query,
					const std::string& body, mj::Value* json, std::string* raw) {
	iot::http::Request req;
	req.method = method;
	req.url = iot::http::BuildActionUrl(server_, action, query);
	req.body = body;
	req.timeoutMs = cfg_.timeoutMs;
	req.insecureTls = cfg_.insecureTls;
	req.headers.emplace_back("X-Api-Key", cfg_.deviceKey);
	if (!body.empty()) req.headers.emplace_back("Content-Type", "application/json");

	iot::http::Response resp;
	if (!iot::http::Perform(req, resp)) {
		Log("%s %s: %s", method.c_str(), action.c_str(), resp.error.c_str());
		return false;
	}
	// Binary mode (download chunks): any HTTP 200 body is accepted as-is, no JSON check.
	if (raw && resp.status == 200) {
		raw->swap(resp.body);
		return true;
	}
	// JSON mode: the server signals success with {"ok": true, ...} and failure with {"ok": false, "error": ...}.
	mj::Value v;
	if (!mj::Value::parse(resp.body, v) || !v["ok"].asBool()) {
		Log("%s %s: HTTP %d %s", method.c_str(), action.c_str(), resp.status, v["error"].asString().c_str());
		return false;
	}
	if (json) *json = std::move(v);
	return true;
}

// Locates a server and makes it the current one (see header).
bool IotDevice::Discover() {
	iot::discovery::PingInfo info;                           // answer of the found server (url, name, poll interval)
	if (!locator_.Locate(info, lastFailed_)) return false;
	server_ = info.url;
	lastFailed_.clear();
	failures_ = 0;
	pollInterval_ = info.pollInterval;
	Log("connected to server '%s' (%s)", info.server.c_str(), info.url.c_str());
	// Persist the known-server list only when discovery changed it (avoids rewriting the executable).
	if (locator_.Known() != state_.knownServers) {
		state_.knownServers = locator_.Known();
		SaveState();
	}
	return true;
}

// Sends one heartbeat and processes the server's reply and queued commands (see header).
bool IotDevice::Heartbeat() {
	double voltage, current;                                 // sensor readings in V / A for this heartbeat
	SampleSensors(voltage, current);
	// Determine which local address is used to reach the server (reported so the manager sees the device IP).
	iot::http::Url u;
	std::string localIp;
	if (iot::http::ParseUrl(server_, u)) localIp = iot::http::LocalAddressTowards(u.host, u.port);

	// Heartbeat payload: identity, network, platform, sensors, plugins, upgrade methods, params and alarms.
	mj::Value body = mj::Value::MakeObject();
	body["device_id"] = state_.deviceId;
	body["tag"] = state_.tag;
	body["firmware"] = state_.firmware;
	body["local_ip"] = localIp;
	body["platform"] = PluginHost::HostPlatform();
	body["voltage"] = voltage;
	body["current"] = current;
	if (plugins_) body["plugins"] = plugins_->Report();
	body["upgrade_methods"] = UpgradeMethods();
	std::vector<std::string> alarms = EvaluateAlarms(voltage, current);   // active alarm names for this reading
	mj::Value params, alarmArr = mj::Value::MakeArray();     // parsed firmware parameters; alarms as JSON array
	if (mj::Value::parse(state_.paramsJson, params)) body["params"] = params;
	for (const auto& a : alarms) alarmArr.push(a);
	body["alarms"] = alarmArr;

	mj::Value resp;                                          // server reply: tag, poll_interval, console flag, commands
	if (!Api("POST", "heartbeat", std::string(), body.dump(), &resp)) return false;

	// The manager may have renamed the device; an empty tag in the reply means "no change".
	std::string tag = resp["tag"].asString();
	if (!tag.empty() && tag != state_.tag) {
		state_.tag = tag;
		SaveState();
		Log("tag changed by manager: %s", tag.c_str());
	}
	pollInterval_ = static_cast<int>(std::max<long long>(1, resp["poll_interval"].asInt(pollInterval_)));   // keep current value if absent, never below 1 s
	// Publish a fresh copy of the device data for the console thread (it must never read state_ directly).
	{
		std::lock_guard<std::mutex> lock(snapMutex_);
		snap_.server = server_;
		snap_.deviceId = state_.deviceId;
		snap_.tag = state_.tag;
		snap_.firmware = state_.firmware;
		snap_.localIp = localIp;
		snap_.voltage = voltage;
		snap_.current = current;
		snap_.pluginsJson = body["plugins"].dump();
		snap_.knownServers = locator_.Known();
		snap_.paramsJson = state_.paramsJson;
		snap_.alarms = alarms;
		snap_.flashJson = store_.state["flash"].dump();
		snap_.embeddedBytes = store_.DataSize();
	}
	// executable firmware: report completion after the restart into the new program.
	// DoUpgrade stored this record in the embedded data before swapping the executable; the first successful
	// heartbeat of the new program sends the "installed" report and clears it so it is sent only once.
	const mj::Value pending = store_.state["pending_report"];   // copy: {command_id, version, message} or null
	if (pending.isObject()) {
		ReportProgress(pending["command_id"].asInt(), "installed", 100, pending["message"].asString(), pending["version"].asString());
		store_.state["pending_report"] = mj::Value();
		SaveState();
	}
	// A manager opened the console window for this device: start streaming if not already running.
	if (resp["console"].asBool() && !consoleActive_) StartConsole();
	// Execute queued commands in order; stop early if one of them uninstalled the device or a stop was requested.
	for (const auto& cmd : resp["commands"].items()) {
		HandleCommand(cmd);
		if (uninstalled_ || s_stop) break;
	}
	return true;
}

// Logs and sends a firmware command progress report (see header).
void IotDevice::ReportProgress(long long commandId, const std::string& stage, int percent,
							   const std::string& message, const std::string& firmware) {
	mj::Value body = mj::Value::MakeObject();
	body["device_id"] = state_.deviceId;
	body["command_id"] = commandId;
	body["stage"] = stage;
	body["percent"] = percent;
	body["message"] = message;
	if (!firmware.empty()) body["firmware"] = firmware;
	Log("progress: %s %d%% %s", stage.c_str(), percent, message.c_str());
	SendProgress(body);
}

// Logs and sends a plugin command progress report (see header).
void IotDevice::ReportPluginProgress(long long commandId, const std::string& plugin, const std::string& version,
									 const std::string& stage, int percent, const std::string& message) {
	mj::Value body = mj::Value::MakeObject();
	body["device_id"] = state_.deviceId;
	body["command_id"] = commandId;
	body["plugin"] = plugin;
	body["version"] = version;
	body["stage"] = stage;
	body["percent"] = percent;
	body["message"] = message;
	Log("plugin %s: %s %d%% %s", plugin.c_str(), stage.c_str(), percent, message.c_str());
	SendProgress(body);
}

// POSTs a progress report with up to 3 attempts; gives up silently (beyond Api's log) after that.
void IotDevice::SendProgress(const mj::Value& body) {
	for (int attempt = 0; attempt < 3 && !s_stop; ++attempt) {
		if (Api("POST", "progress", std::string(), body.dump(), nullptr)) return;
		std::this_thread::sleep_for(std::chrono::milliseconds(500));
	}
}

// Dispatches one server command to its handler (see header).
void IotDevice::HandleCommand(const mj::Value& cmd) {
	long long id = cmd["id"].asInt();                        // server command id, echoed in progress reports
	std::string type = cmd["type"].asString();               // command kind (upgrade, uninstall, install_plugin, remove_plugin)
	Log("command #%lld: %s", id, type.c_str());
	if (type == "upgrade") DoUpgrade(id, cmd["firmware"], cmd["params"], cmd["method"].asString());
	else if (type == "uninstall") DoUninstall(id);
	else if (type == "install_plugin") DoInstallPlugin(id, cmd["plugin"]);
	else if (type == "remove_plugin") DoRemovePlugin(id, cmd["plugin"]["name"].asString());
	else Log("unknown command type '%s' ignored", type.c_str());
}

// Chunked, resumable download of a firmware/plugin image (see header).
bool IotDevice::Download(const std::string& action, long long id, long long size, std::string& image,
						 const std::function<void(int, size_t)>& onProgress) {
	image.clear();
	image.reserve(static_cast<size_t>(size));
	// Chunk size: about 1/20 of the image (~5% progress steps), limited to 4 KB .. 64 KB per request.
	const long long chunk = std::max<long long>(4096, std::min<long long>(64 * 1024, size / 20));
	int lastPct = -1;                                        // last percentage passed to onProgress (-1 = none yet)
	while (static_cast<long long>(image.size()) < size && !s_stop) {
		std::string part;                                    // data of the current chunk
		// Request the next chunk starting at the number of bytes already received.
		std::string q = "id=" + std::to_string(id) + "&offset=" + std::to_string(image.size()) +
						"&length=" + std::to_string(chunk);
		bool ok = false;                                     // true once this chunk was received (empty reply = failure)
		for (int attempt = 0; attempt < 3 && !ok && !s_stop; ++attempt) {
			ok = Api("GET", action, q, std::string(), nullptr, &part) && !part.empty();
			if (!ok) {
				std::this_thread::sleep_for(std::chrono::seconds(1));
				// After the second failure assume the server is gone: search for another one (the failed server
				// is tried last) and continue the download from the same offset there.
				if (attempt == 1) {
					lastFailed_ = server_;
					if (Discover()) Log("download continues via %s", server_.c_str());
				}
			}
		}
		if (!ok) return false;
		image += part;
		int pct = static_cast<int>(image.size() * 100 / static_cast<size_t>(size));
		if (pct != lastPct) {
			onProgress(pct, image.size());
			lastPct = pct;
		}
	}
	return !s_stop && static_cast<long long>(image.size()) == size;
}

// Downloads, verifies, loads and persists a plugin (see header).
void IotDevice::DoInstallPlugin(long long commandId, const mj::Value& p) {
	const std::string name = p["name"].asString();           // plugin name (must pass PluginHost::ValidName)
	const std::string version = p["version"].asString();     // plugin version text, reported back
	const std::string platform = p["platform"].asString();   // platform the plugin binary was built for
	const long long id = p["id"].asInt();                    // server-side plugin id used for plugin_chunk downloads
	const long long size = p["size"].asInt();                // image size in bytes
	const uint32_t expectedCrc = static_cast<uint32_t>(p["crc32"].asInt());   // CRC-32 the downloaded image must match

	// Reject bad descriptors and binaries for another OS/architecture before downloading anything.

	if (!PluginHost::ValidName(name) || id <= 0 || size <= 0) {
		ReportPluginProgress(commandId, PluginHost::ValidName(name) ? name : "invalid", version, "failed", 0, "invalid plugin descriptor");
		return;
	}
	if (!PluginHost::PlatformMatches(platform)) {
		ReportPluginProgress(commandId, name, version, "failed", 0,
			"plugin is built for " + platform + ", this device is " + PluginHost::HostPlatform());
		return;
	}
	busy_ = true;                                            // must be reset on every exit path below
	ReportPluginProgress(commandId, name, version, "downloading", 0, "downloading " + name + " " + version);
	std::string image;                                       // downloaded plugin binary
	int lastPct = 0;                                         // last download percentage, reported on failure
	bool ok = Download("plugin_chunk", id, size, image, [&](int pct, size_t got) {
		lastPct = pct;
		ReportPluginProgress(commandId, name, version, "downloading", pct, std::to_string(got) + "/" + std::to_string(size) + " bytes");
	});
	if (s_stop) { busy_ = false; return; }                   // shutting down: no failure report
	if (!ok) {
		ReportPluginProgress(commandId, name, version, "failed", lastPct, "download failed");
		busy_ = false;
		return;
	}
	ReportPluginProgress(commandId, name, version, "verifying", 100, "checking CRC32");
	if (Crc32(image) != expectedCrc) {
		ReportPluginProgress(commandId, name, version, "failed", 0, "CRC mismatch");
		busy_ = false;
		return;
	}
	// PluginHost loads the plugin (replacing an older version of the same name); persist only on success.
	ReportPluginProgress(commandId, name, version, "installing", 50, "loading plugin");
	std::string err;
	if (!plugins_->Install(name, version, image, err)) {
		ReportPluginProgress(commandId, name, version, "failed", 0, err);
		busy_ = false;
		return;
	}
	state_.plugins = plugins_->Records();                    // PluginHost is the source of truth for the installed set
	SaveState();
	ReportPluginProgress(commandId, name, version, "running", 100, "plugin " + name + " " + version + " running");
	busy_ = false;
}

// Unloads and deletes a plugin, then persists the new plugin list (see header).
// Invalid names are ignored without a report; a removal error is reported in the "removed" message.
void IotDevice::DoRemovePlugin(long long commandId, const std::string& name) {
	if (!PluginHost::ValidName(name)) return;
	ReportPluginProgress(commandId, name, std::string(), "removing", 50, "stopping and removing plugin");
	std::string err;
	plugins_->Remove(name, err);
	state_.plugins = plugins_->Records();
	SaveState();
	ReportPluginProgress(commandId, name, std::string(), "removed", 100, err.empty() ? "plugin removed" : err);
}

// Compares sensor readings with the firmware parameter limits; logs alarms when they start or clear.
// Missing or non-numeric limits are simply not checked.
std::vector<std::string> IotDevice::EvaluateAlarms(double voltage, double current) {
	mj::Value p;                                             // firmware parameters (limits)
	mj::Value::parse(state_.paramsJson, p);
	// key: parameter name; alarm: alarm name; value: measured value; low: true = alarm when below the limit.
	struct Rule { const char* key; const char* alarm; double value; bool low; const char* unit; };
	const Rule rules[] = {
		{ "low_voltage_limit", "LOW_VOLTAGE", voltage, true, "V" },
		{ "high_voltage_limit", "HIGH_VOLTAGE", voltage, false, "V" },
		{ "low_current_limit", "LOW_CURRENT", current, true, "A" },
		{ "high_current_limit", "HIGH_CURRENT", current, false, "A" },
	};
	std::vector<std::string> active;                         // alarms active for this reading
	for (const auto& r : rules) {
		if (!p.has(r.key) || !p[r.key].isNumber()) continue;
		double limit = p[r.key].asDouble();
		bool on = r.low ? r.value < limit : r.value > limit; // alarm condition now
		bool was = std::find(alarms_.begin(), alarms_.end(), r.alarm) != alarms_.end();   // alarm condition at the previous evaluation

		if (on) active.push_back(r.alarm);
		if (on && !was) Log("ALARM %s: %.3f %s %s limit %.3f %s", r.alarm, r.value, r.unit, r.low ? "below" : "above", limit, r.unit);
		if (!on && was) Log("alarm cleared: %s (%.3f %s)", r.alarm, r.value, r.unit);
	}
	alarms_ = active;
	return active;
}

// Firmware upgrade: download, verify, install via the chosen method, report progress (see header).
void IotDevice::DoUpgrade(long long commandId, const mj::Value& fw, const mj::Value& params, std::string method) {
	const long long fwId = fw["id"].asInt();                 // server-side firmware id used for fw_chunk downloads
	const long long size = fw["size"].asInt();               // image size in bytes
	const uint32_t expectedCrc = static_cast<uint32_t>(fw["crc32"].asInt());   // CRC-32 the image must match
	const std::string version = fw["version"].asString();    // new firmware version string
	if (method.empty()) method = "flash";                    // older servers send no method

	if (fwId <= 0 || size <= 0 || version.empty()) {
		ReportProgress(commandId, "failed", 0, "invalid firmware descriptor");
		return;
	}
	// Check that this platform offers the requested method and whether it replaces the executable.
	bool supported = false, executable = false;              // method found in UpgradeMethods(); method swaps the program
	const mj::Value methods = UpgradeMethods();   // keep the temporary alive for the loop
	for (const auto& m : methods.items())
		if (m["id"].asString() == method) { supported = true; executable = m["executable"].asBool(); }
	if (!supported) {
		ReportProgress(commandId, "failed", 0, "upgrade method '" + method + "' is not supported on " + PluginHost::HostPlatform());
		return;
	}
	busy_ = true;                                            // reset on every exit path (directly or via 'fail')
	Log("firmware upgrade to %s using method '%s'", version.c_str(), method.c_str());

	// 1) download in chunks, reporting progress
	std::string image;                                       // downloaded firmware image
	int lastPct = 0;                                         // last download percentage, reported on failure
	ReportProgress(commandId, "downloading", 0, "downloading " + version);
	bool downloaded = Download("fw_chunk", fwId, size, image, [&](int pct, size_t got) {
		lastPct = pct;
		ReportProgress(commandId, "downloading", pct, std::to_string(got) + "/" + std::to_string(size) + " bytes");
	});
	if (s_stop) { busy_ = false; return; }                   // shutting down: abandon silently, the server may resend
	if (!downloaded) {
		ReportProgress(commandId, "failed", lastPct, "download failed");
		busy_ = false;
		return;
	}

	// 2) verify
	ReportProgress(commandId, "verifying", 100, "checking CRC32");
	uint32_t crc = Crc32(image);                             // actual CRC, also stored in the flash bank metadata
	if (static_cast<long long>(image.size()) != size || crc != expectedCrc) {
		ReportProgress(commandId, "failed", 0, "CRC mismatch");
		busy_ = false;
		return;
	}

	// firmware parameters take effect together with the new firmware: they are merged into state_ only
	// once the image has been written, so a failed install never leaves new limits with old firmware.
	const std::string oldFirmware = state_.firmware, oldParams = state_.paramsJson;   // rollback values for 'fail'
	std::string applied;                                     // human readable "key=value, ..." list of merged parameters (for logs/reports)
	// Sets the new firmware version and merges 'params' into the existing parameters (new keys added,
	// existing keys overwritten, others kept). Changes state_ in memory only; the caller saves.
	auto applyFirmware = [&] {
		state_.firmware = version;
		if (params.isObject() && params.size() > 0) {
			mj::Value current;
			if (!mj::Value::parse(state_.paramsJson, current) || !current.isObject()) current = mj::Value::MakeObject();
			for (const auto& kv : params.members()) {
				current[kv.first] = kv.second;
				applied += (applied.empty() ? "" : ", ") + kv.first + "=" + kv.second.asString();
			}
			state_.paramsJson = current.dump();
		}
	};
	// Rolls back firmware version and parameters, reports "failed" with reason 'why' and clears busy_.
	auto fail = [&](const std::string& why) {
		state_.firmware = oldFirmware;
		state_.paramsJson = oldParams;
		ReportProgress(commandId, "failed", 0, why);
		busy_ = false;
	};

	if (executable) {
		// 3a) executable firmware: replace the client program, keep the embedded data, restart into it
		// Refuse images that are not an executable for this OS/architecture - running them would brick the device.
		std::string platform = iot::DetectBinaryPlatform(image);   // platform parsed from the PE/ELF/Mach-O header, empty = not an executable
		if (platform.empty() || !iot::BinaryPlatformMatches(platform, PluginHost::HostPlatform())) {
			fail("firmware is not a client executable for " + PluginHost::HostPlatform() +
				(platform.empty() ? std::string(" (not an executable)") : " (built for " + platform + ")"));
			return;
		}
		ReportProgress(commandId, "installing", 50, "writing new executable (" + std::string(EmbeddedStore::MethodDescription()) + ")");
		applyFirmware();
		// The new program cannot know which command installed it, so the final "installed" report is stored
		// in the embedded data now (it is carried over into the new executable) and sent by its first heartbeat.
		mj::Value pending = mj::Value::MakeObject();
		pending["command_id"] = commandId;
		pending["version"] = version;
		pending["message"] = "firmware " + version + " installed via " + method + (applied.empty() ? "" : " (" + applied + ")");
		store_.state["pending_report"] = pending;
		FillStore();                                         // ReplaceProgram writes store_ (with new firmware/params) behind the new image
		std::string err;
		if (!store_.ReplaceProgram(image, err)) {
			store_.state["pending_report"] = mj::Value();    // nothing was swapped: drop the pending report again
			fail("cannot replace executable: " + err);
			return;
		}
		if (!applied.empty()) Log("firmware parameters applied: %s", applied.c_str());
		ReportProgress(commandId, "restarting", 100, "restarting into firmware " + version);
		// Run() sees this flag, leaves its loop, shuts down cleanly and relaunches the new executable.
		restartRequested_ = true;
		busy_ = false;
		return;
	}

	// 3b) image firmware: write it into the embedded flash (single bank or A/B)
	// The simulated flash is stored as blobs "fw:A" / "fw:B" plus metadata in state["flash"] = {active, banks{A,B}}.
	mj::Value& flash = store_.state["flash"];                // reference: edits go straight into the store
	if (!flash.isObject()) flash = mj::Value::MakeObject();
	const std::string active = flash["active"].asString("A");   // bank currently running (default A)
	// Target bank: A/B writes the inactive bank (old image stays as fallback); flash overwrites the active one.
	const std::string bank = method == "ab" ? (active == "A" ? "B" : "A") : active;
	// Simulated write time: 10 steps x 300 ms, reported as 9..90 %.
	const size_t steps = 10;
	for (size_t i = 0; i < steps && !s_stop; ++i) {
		std::this_thread::sleep_for(std::chrono::milliseconds(300));
		ReportProgress(commandId, "installing", static_cast<int>((i + 1) * 90 / steps), "writing bank " + bank);
	}
	mj::Value info = mj::Value::MakeObject();                // bank metadata {version, size, crc32}
	info["version"] = version;
	info["size"] = size;
	info["crc32"] = static_cast<long long>(crc);
	store_.blobs["fw:" + bank] = image;
	flash["banks"][bank] = info;
	std::string err;
	if (method == "ab") {
		// write the inactive bank first, self-test it, then switch:
		// save the data with the still-old active bank, then re-read the new bank from the executable and
		// check its CRC. If that fails the device stays on the old bank (fail() also rolls back version/params).
		if (!SaveState() || !store_.VerifyBlob("fw:" + bank, crc, err)) {
			fail("A/B self-test of bank " + bank + " failed, staying on bank " + active + (err.empty() ? "" : ": " + err));
			return;
		}
		ReportProgress(commandId, "installing", 95, "bank " + bank + " verified, switching from bank " + active);
	}
	// Activate the bank and the new parameters together and persist both in one write.
	flash["active"] = bank;
	applyFirmware();
	if (!SaveState()) {
		fail("cannot write firmware into the executable");
		return;
	}
	if (!applied.empty()) Log("firmware parameters applied: %s", applied.c_str());
	// Bank summary appended to the final "installed" report.
	std::string note = method == "ab" ? " (bank " + bank + " active, previous image kept in bank " + active + ")" : " (bank " + bank + ")";
	ReportProgress(commandId, "installed", 100, "firmware " + version + " installed" + note + (applied.empty() ? "" : " (" + applied + ")"), version);
	busy_ = false;
}

// Erases all embedded data and marks the device uninstalled (see header). An erase error is only logged;
// the "uninstalled" report is sent regardless and the process exits afterwards.
void IotDevice::DoUninstall(long long commandId) {
	ReportProgress(commandId, "uninstalling", 50, "erasing device data");
	if (plugins_) plugins_->UnloadAll();
	std::string err;
	if (!store_.Erase(err)) Log("erase failed: %s", err.c_str());
	ReportProgress(commandId, "uninstalled", 100, "device uninstalled (embedded data erased)");
	uninstalled_ = true;
}

// Device life cycle: startup, discovery/heartbeat loop, shutdown and optional restart (see header).
int IotDevice::Run() {
	// Remove temporary files left by an earlier executable swap or by crashed plugin loads.
	EmbeddedStore::CleanupLeftovers();
	PluginHost::CleanupStale();
	// Only one process may run from the same executable, otherwise both would rewrite its embedded data.
	std::string lockErr;
	if (!store_.AcquireInstanceLock(lockErr)) {
		std::fprintf(stderr, "%s\n", lockErr.c_str());
		return 3;
	}
	if (!LoadState()) return 2;
	Log("device %s (fw %s, %s) starting - automatic server discovery (%zu configured, %zu known, %zu bootstrap, scan %s)%s",
		state_.deviceId.c_str(), state_.firmware.c_str(), PlatformName(), cfg_.servers.size(),
		state_.knownServers.size(), bootstrapCount_, !cfg_.autoScan ? "off" : (cfg_.scanSubnet ? "local network" : "this machine"),
		iot::http::HttpsSupported() ? "" : " [https disabled in this build]");
	// With no configured/known/bootstrap server and scanning disabled the device could never connect.
	if (cfg_.servers.empty() && state_.knownServers.empty() && bootstrapCount_ == 0 && !cfg_.autoScan) {
		std::fprintf(stderr, "No servers configured and automatic scan disabled.\n");
		return 2;
	}
	Log("device data embedded in %s (%zu bytes)", EmbeddedStore::ExecutablePath().c_str(), store_.DataSize());
	// Start the plugins persisted in the executable and log their status.
	plugins_ = std::make_unique<PluginHost>(state_.deviceId);
	plugins_->LoadAll(state_.plugins);
	const mj::Value report = plugins_->Report();   // keep the temporary alive for the loop
	for (const auto& p : report.items())
		Log("plugin %s %s: %s %s", p["name"].asString().c_str(), p["version"].asString().c_str(),
			p["status"].asString().c_str(), p["message"].asString().c_str());

	// Main loop. Without a server: discover with exponential backoff (2, 4, 8 ... 30 s).
	// With a server: heartbeat every pollInterval_ seconds; two failed heartbeats in a row drop the
	// server (remembered in lastFailed_ so it is tried last) and start a new search.
	int backoff = 2;                                         // seconds to wait before the next discovery attempt
	while (!s_stop && !uninstalled_ && !restartRequested_) {
		if (server_.empty()) {
			if (!Discover()) {
				Log("no server reachable, retrying in %d s", backoff);
				SleepSeconds(backoff);
				backoff = std::min(backoff * 2, 30);
				continue;
			}
			backoff = 2;
		}
		if (Heartbeat()) {
			failures_ = 0;
		} else if (++failures_ >= 2) {
			Log("lost server %s, searching again", server_.c_str());
			lastFailed_ = server_;
			server_.clear();
			continue;
		}
		if (!uninstalled_ && !restartRequested_) SleepSeconds(pollInterval_);
	}
	// Shutdown: end the console session, wait for its thread and stop all plugins.
	consoleActive_ = false;
	if (consoleThread_.joinable()) consoleThread_.join();
	if (plugins_) plugins_->UnloadAll();
	int rc = 0;                                              // process exit code
	// Restart flow after an executable upgrade: Windows launches the new executable as a new process and
	// this one exits; POSIX exec()s the new program in place with the same arguments (args_).
	if (restartRequested_) {
		Log("restarting into the new firmware executable");
		std::string err;
		if (!store_.Restart(args_, err)) {   // POSIX: does not return on success
			Log("restart failed: %s - start the executable again manually", err.c_str());
			rc = 4;
		}
	} else {
		Log(uninstalled_ ? "uninstalled - exiting" : "stopped");
	}
	store_.SpawnReaperIfNeeded();          // Windows: delete the renamed old image after exit
	return rc;
}

// Starts a new console session thread (see header). Called from Heartbeat() on the main thread.
void IotDevice::StartConsole() {
	if (consoleThread_.joinable()) consoleThread_.join();   // previous session already ended
	consoleActive_ = true;
	Log("console session opened by manager");
	consoleThread_ = std::thread([this] { ConsoleLoop(); });
}

// Streams console lines to the server and runs console commands while a manager watches.
// Runs on consoleThread_; uses only the Snapshot copy, the thread-safe ConsoleBuffer and atomics.
void IotDevice::ConsoleLoop() {
	uint64_t latest = Console().Latest();                    // newest console line when the session starts
	uint64_t last = latest > 100 ? latest - 100 : 0;          // send recent history first
	while (!s_stop && consoleActive_) {
		// Take a private copy of the device data; the lock is held only for the copy.
		Snapshot s;
		{
			std::lock_guard<std::mutex> lock(snapMutex_);
			s = snap_;
		}
		if (s.server.empty()) {                              // no heartbeat succeeded yet: nowhere to send
			std::this_thread::sleep_for(std::chrono::seconds(1));
			continue;
		}
		uint64_t before = last;                              // position before this batch, restored if sending fails
		mj::Value lines = mj::Value::MakeArray();
		for (const auto& l : Console().Since(last)) lines.push(l);
		mj::Value body = mj::Value::MakeObject();
		body["device_id"] = s.deviceId;
		body["lines"] = lines;

		// Built directly instead of via Api(): Api() reads server_ (owned by the main thread) and logs every
		// failure, which would feed error lines into the very console being streamed. The timeout is 3 s
		// longer than normal, presumably so the server can hold the request briefly while waiting for input.
		iot::http::Request req;
		req.method = "POST";
		req.url = iot::http::BuildActionUrl(s.server, "console_sync");
		req.body = body.dump();
		req.timeoutMs = cfg_.timeoutMs + 3000;
		req.insecureTls = cfg_.insecureTls;
		req.headers.emplace_back("X-Api-Key", cfg_.deviceKey);
		req.headers.emplace_back("Content-Type", "application/json");
		iot::http::Response resp;
		mj::Value v;
		if (!iot::http::Perform(req, resp) || resp.status != 200 || !mj::Value::parse(resp.body, v) || !v["ok"].asBool()) {
			last = before;                                     // resend these lines next time
			std::this_thread::sleep_for(std::chrono::seconds(1));
			continue;
		}
		if (!v["active"].asBool()) break;                    // manager closed the console window
		// Echo each typed command like a shell prompt, then print its output (both reach the manager next round).
		for (const auto& c : v["commands"].items()) {
			std::string cmd = c.asString();
			ConsolePrint("device> " + cmd);
			for (const auto& line : ConsoleCommand(cmd, s)) ConsolePrint(line);
		}
	}
	consoleActive_ = false;
	if (!s_stop) Log("console session closed");
}

// Built-in commands of the simulated device console (read-only; nothing is executed on the host OS).
// Runs on the console thread: uses only 's', the ConsoleBuffer and the atomic busy_.
std::vector<std::string> IotDevice::ConsoleCommand(const std::string& line, const Snapshot& s) {
	// Split into the first word (command, lower-cased) and the trimmed rest of the line (argument).
	std::istringstream in(line);
	std::string cmd, arg;
	in >> cmd;
	std::getline(in, arg);
	arg = Trim(arg);
	for (char& ch : cmd) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
	long long up = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - startTime_).count();   // uptime in seconds
	std::vector<std::string> out;                            // output lines returned to the caller
	// Formats one double with a printf format such as "%.3f V".
	auto fmt = [](const char* f, double v) { char b[64]; std::snprintf(b, sizeof(b), f, v); return std::string(b); };

	if (cmd == "help" || cmd == "?") {
		out = { "Simulated device console - commands:",
			"  help             this list",
			"  status           device summary",
			"  sensors          voltage / current readings, limits and alarms",
			"  params           firmware parameters (set by firmware upgrades)",
			"  flash            firmware banks and supported upgrade methods",
			"  plugins          installed plugins and their telemetry",
			"  net              server connection and known servers",
			"  uptime           time since start",
			"  log [n]          last n console lines (default 20)",
			"  version          client version and platform",
			"  echo <text>      print text",
			"  clear            clear the manager's console window" };
	} else if (cmd == "status") {
		out = { "device id : " + s.deviceId, "tag       : " + s.tag, "firmware  : " + s.firmware,
			"platform  : " + PluginHost::HostPlatform(), "server    : " + s.server, "uptime    : " + FormatDuration(up),
			"activity  : " + std::string(busy_ ? "busy (install in progress)" : "idle") };
		std::string a;                                       // comma separated active alarms
		for (const auto& x : s.alarms) a += (a.empty() ? "" : ", ") + x;
		out.push_back("alarms    : " + (a.empty() ? std::string("none") : a));
		out.push_back("storage   : " + std::to_string(s.embeddedBytes) + " bytes embedded in the executable (no data files)");
	} else if (cmd == "flash") {
		mj::Value f;                                         // flash metadata {active, banks}
		mj::Value::parse(s.flashJson, f);
		if (!f.isObject() || f["banks"].size() == 0) out.push_back("flash: no firmware image stored (factory firmware " + s.firmware + ")");
		for (const auto& b : f["banks"].members())
			out.push_back("bank " + b.first + (b.first == f["active"].asString("A") ? " (active)" : "         ") + " : " +
				b.second["version"].asString() + ", " + b.second["size"].asString() + " bytes, crc32 " + b.second["crc32"].asString());
		out.push_back("upgrade methods on " + PluginHost::HostPlatform() + ":");
		const mj::Value methods = UpgradeMethods();
		for (const auto& m : methods.items()) out.push_back("  " + m["id"].asString() + " - " + m["name"].asString());
	} else if (cmd == "sensors") {
		mj::Value p;
		mj::Value::parse(s.paramsJson, p);
		// Returns "  (<key> <value> <unit>)" if that limit parameter is set, otherwise an empty string.
		auto limit = [&](const char* key, const char* unit) {
			return p.has(key) ? std::string("  (") + key + " " + p[key].asString() + " " + unit + ")" : std::string();
		};
		out = { "voltage   : " + fmt("%.3f V", s.voltage) + limit("low_voltage_limit", "V") + limit("high_voltage_limit", "V"),
			"current   : " + fmt("%.3f A", s.current) + limit("low_current_limit", "A") + limit("high_current_limit", "A"),
			"power     : " + fmt("%.3f W", s.voltage * s.current) };
		for (const auto& x : s.alarms) out.push_back("ALARM     : " + x);
	} else if (cmd == "params") {
		mj::Value p;
		if (!mj::Value::parse(s.paramsJson, p) || p.size() == 0) out.push_back("no firmware parameters set");
		for (const auto& kv : p.members()) out.push_back(kv.first + " = " + kv.second.asString());
	} else if (cmd == "plugins") {
		mj::Value p;
		if (!mj::Value::parse(s.pluginsJson, p) || p.size() == 0) out.push_back("no plugins installed");
		for (const auto& item : p.items())
			out.push_back(item["name"].asString() + " " + item["version"].asString() + " [" + item["status"].asString() + "] " +
				(item["telemetry"].size() ? item["telemetry"].dump() : item["message"].asString()));
	} else if (cmd == "net") {
		out = { "server    : " + s.server, "local ip  : " + s.localIp, "known servers:" };
		for (const auto& k : s.knownServers) out.push_back("  " + k);
	} else if (cmd == "uptime") {
		out.push_back("up " + FormatDuration(up));
	} else if (cmd == "log") {
		int n = arg.empty() ? 20 : std::max(1, std::min(200, std::atoi(arg.c_str())));   // line count, default 20, clamped 1..200
		out = Console().Tail(static_cast<size_t>(n));
	} else if (cmd == "version") {
		out.push_back("IOT Client simulator 1.0 (" + PluginHost::HostPlatform() + ", plugin API " + std::to_string(IOT_PLUGIN_API_VERSION) + ")");
	} else if (cmd == "echo") {
		out.push_back(arg);
	} else if (!cmd.empty()) {
		out.push_back("unknown command '" + cmd + "' - type help");
	}
	return out;
}

// Program entry point.
// 1) Maintenance modes that run and exit without starting the device: --reap (internal helper),
//    --clone, --info, --factory-reset.
// 2) Otherwise build ClientConfig from client.conf / --config and the command line, install signal handlers
//    and run the device. Returns the process exit code (0 ok, 2 usage/config/data error, others from Run()).
int main(int argc, char* argv[]) {
	// --reap <a> <b>: internal helper process spawned on Windows after an executable swap to delete the old,
	// renamed image once the original process has exited (see EmbeddedStore::SpawnReaperIfNeeded).
	if (argc >= 4 && std::string(argv[1]) == "--reap") return EmbeddedStore::RunReaper(argv[2], argv[3]);
	// First pass: one-shot maintenance options (handled before any config parsing).
	for (int i = 1; i < argc; ++i) {
		std::string a = argv[i];
		// --clone <file>: copy this program without its embedded data -> a brand-new device.
		if (a == "--clone" && i + 1 < argc) {
			std::string err;
			if (!EmbeddedStore::Clone(argv[i + 1], err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 2; }
			std::printf("new device written to %s\n", argv[i + 1]);
			return 0;
		}
		// --info: dump the embedded data; --factory-reset: erase it (needs the instance lock so a running
		// device from the same executable is not modified underneath).
		if (a == "--info" || a == "--factory-reset") {
			EmbeddedStore store;
			std::string err;
			if (!store.Load(err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 2; }
			if (a == "--factory-reset") {
				if (!store.AcquireInstanceLock(err) || !store.Erase(err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 2; }
				std::printf("embedded data erased - next start is a brand-new device\n");
				return 0;
			}
			std::printf("executable : %s\nprogram    : %zu bytes\ndata       : %zu bytes\n", EmbeddedStore::ExecutablePath().c_str(),
				store.ProgramSize(), store.DataSize());
			std::printf("state      : %s\n", store.state.dump().c_str());
			for (const auto& b : store.blobs) std::printf("blob       : %s (%zu bytes)\n", b.first.c_str(), b.second.size());
			return 0;
		}
	}
	// Second pass: find the config file (and --help). The config file is applied first so that command-line
	// options parsed afterwards override it.
	ClientConfig cfg;
	std::string configFile = "client.conf";                  // default config, relative to the working directory
	bool explicitConfig = false;                             // true if --config was given (then the file must exist)
	for (int i = 1; i < argc; ++i) {
		std::string a = argv[i];
		if (a == "--config" && i + 1 < argc) { configFile = argv[++i]; explicitConfig = true; }
		else if (a == "--help" || a == "-h") { PrintUsage(); return 0; }
	}
	{
		std::ifstream probe(configFile);                     // only checks that the file can be opened
		if (probe) {
			for (const auto& kv : ReadKeyValueFile(configFile)) ApplyConfigKey(cfg, kv.first, kv.second);
		} else if (explicitConfig) {
			std::fprintf(stderr, "Cannot open config file '%s'.\n", configFile.c_str());
			return 2;
		}
	}
	// Third pass: all regular options. Unknown options print the usage and fail.
	std::vector<std::string> cliServers;                     // --server values; if any, they replace the config's server list
	for (int i = 1; i < argc; ++i) {
		std::string a = argv[i];
		// Consumes the option's value (next argument) into 'dst'; leaves 'dst' unchanged if it is missing.
		auto next = [&](std::string& dst) { if (i + 1 < argc) dst = argv[++i]; };
		std::string v;                                       // scratch value for list options
		if (a == "--config") ++i;                            // already handled in the second pass; skip its value
		else if (a == "--server") { next(v); AddServers(cliServers, v); }
		else if (a == "--key") next(cfg.deviceKey);
		// --state <file> was the old file-based storage; it is rejected with migration instructions.
		else if (a == "--state") {
			std::fprintf(stderr, "--state is no longer supported: the device keeps its data inside the executable.\n"
				"Copy the executable (or use --clone <file>) to simulate another device; migrate old state with --import-state <file>.\n");
			return 2;
		}
		else if (a == "--import-state") next(cfg.importState);
		else if (a == "--tag") next(cfg.tag);
		else if (a == "--firmware") next(cfg.firmware);
		else if (a == "--insecure") cfg.insecureTls = true;
		else if (a == "--no-scan") cfg.autoScan = false;
		else if (a == "--bootstrap") { next(v); cfg.bootstrapOverride = true; cfg.bootstrap.clear(); AddServers(cfg.bootstrap, v); }
		else if (a == "--no-bootstrap") { cfg.bootstrapOverride = true; cfg.bootstrap.clear(); }
		else if (a == "--local-scan-only") cfg.scanSubnet = false;
		else { std::fprintf(stderr, "Unknown option '%s'\n", a.c_str()); PrintUsage(); return 2; }
	}
	if (!cliServers.empty()) cfg.servers = cliServers;

	// Ctrl+C / termination request a clean shutdown; SIGPIPE (POSIX) is ignored so a closed socket
	// returns an error instead of killing the process.
	std::signal(SIGINT, OnSignal);
	std::signal(SIGTERM, OnSignal);
#ifdef SIGPIPE
	std::signal(SIGPIPE, SIG_IGN);
#endif
	// restart arguments: --import-state is a one-time migration and must not be repeated
	std::vector<std::string> args;                           // argv for a relaunch after an executable upgrade
	for (int i = 0; i < argc; ++i) {
		if (std::string(argv[i]) == "--import-state") { ++i; continue; }
		args.push_back(argv[i]);
	}
	IotDevice device(cfg, args);
	return device.Run();
}
