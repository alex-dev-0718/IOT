// IOT Client.cpp : cross-platform IoT device simulator.
//
// Finds a reachable broadcast server, sends heartbeats (status, IP, tag, firmware, voltage, current),
// executes manager commands (firmware upgrade with progress reporting, uninstall).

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

std::atomic<bool> IotDevice::s_stop{ false };

namespace {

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
class ConsoleBuffer {
public:
	void Add(const std::string& line) {
		std::lock_guard<std::mutex> lock(m_);
		lines_.emplace_back(++seq_, line);
		if (lines_.size() > 500) lines_.pop_front();
	}
	// Lines newer than 'last' (at most 'max'); advances 'last'.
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
	std::vector<std::string> Tail(size_t n) {
		std::lock_guard<std::mutex> lock(m_);
		std::vector<std::string> out;
		size_t start = lines_.size() > n ? lines_.size() - n : 0;
		for (size_t i = start; i < lines_.size(); ++i) out.push_back(lines_[i].second);
		return out;
	}
	uint64_t Latest() {
		std::lock_guard<std::mutex> lock(m_);
		return seq_;
	}
private:
	std::mutex m_;
	std::deque<std::pair<uint64_t, std::string>> lines_;
	uint64_t seq_ = 0;
};

ConsoleBuffer& Console() {
	static ConsoleBuffer buffer;
	return buffer;
}

void ConsolePrint(const std::string& text) {
	std::printf("%s\n", text.c_str());
	std::fflush(stdout);
	Console().Add(text);
}

void Log(const char* fmt, ...) {
	std::time_t now = std::time(nullptr);
	std::tm tmv{};
#ifdef _WIN32
	localtime_s(&tmv, &now);
#else
	localtime_r(&now, &tmv);
#endif
	char line[2048];
	size_t n = std::strftime(line, sizeof(line), "[%H:%M:%S] ", &tmv);
	va_list ap;
	va_start(ap, fmt);
	std::vsnprintf(line + n, sizeof(line) - n, fmt, ap);
	va_end(ap);
	ConsolePrint(line);
}

std::string FormatDuration(long long seconds) {
	char buf[64];
	std::snprintf(buf, sizeof(buf), "%lldd %02lld:%02lld:%02lld", seconds / 86400, (seconds / 3600) % 24, (seconds / 60) % 60, seconds % 60);
	return buf;
}

std::string Trim(const std::string& s) {
	size_t b = s.find_first_not_of(" \t\r\n");
	if (b == std::string::npos) return std::string();
	size_t e = s.find_last_not_of(" \t\r\n");
	return s.substr(b, e - b + 1);
}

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

void AddServers(std::vector<std::string>& list, const std::string& value) {
	std::stringstream ss(value);
	std::string item;
	while (std::getline(ss, item, ',')) {
		item = Trim(item);
		if (!item.empty()) list.push_back(item);
	}
}

std::string NewDeviceId() {
	std::random_device rd;
	std::mt19937_64 gen((static_cast<uint64_t>(rd()) << 32) ^ rd() ^
						static_cast<uint64_t>(std::chrono::high_resolution_clock::now().time_since_epoch().count()));
	static const char* hex = "0123456789ABCDEF";
	std::string id = "DEV-";
	uint64_t v = gen();
	for (int i = 0; i < 12; ++i) {
		id += hex[v & 15];
		v >>= 4;
	}
	return id;
}

void OnSignal(int) { IotDevice::RequestStop(); }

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
		std::vector<std::string> items;
		AddServers(items, v);
		cfg.scanPorts.clear();
		for (const auto& p : items) if (std::atoi(p.c_str()) > 0) cfg.scanPorts.push_back(std::atoi(p.c_str()));
	}
	else if (k == "scan_paths") { cfg.scanPaths.clear(); AddServers(cfg.scanPaths, v); }
	else if (k == "bootstrap") { cfg.bootstrapOverride = true; cfg.bootstrap.clear(); AddServers(cfg.bootstrap, v); }
}

} // namespace

uint32_t Crc32(const std::string& data) {
	static uint32_t table[256];
	static bool init = false;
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

IotDevice::IotDevice(ClientConfig cfg, std::vector<std::string> args) : cfg_(std::move(cfg)), args_(std::move(args)) {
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
	locator_.SetLog([](const std::string& s) { Log("%s", s.c_str()); });
}

bool IotDevice::LoadState() {
	std::string err;
	if (!store_.Load(err)) {
		std::fprintf(stderr, "%s\n", err.c_str());
		return false;
	}
	const mj::Value& s = store_.state;
	state_.deviceId = s["device_id"].asString();
	state_.tag = s["tag"].asString();
	state_.firmware = s["firmware"].asString();
	state_.paramsJson = s["params"].isObject() ? s["params"].dump() : "{}";
	for (const auto& k : s["known_servers"].items()) state_.knownServers.push_back(k.asString());
	for (const auto& p : s["plugins"].items()) {
		PluginRecord r{ p["name"].asString(), p["version"].asString(), store_.blobs["plugin:" + p["name"].asString()] };
		if (!r.name.empty() && !r.image.empty()) state_.plugins.push_back(r);
	}
	if (!cfg_.importState.empty() && !ImportState(cfg_.importState, err)) {
		std::fprintf(stderr, "import failed: %s\n", err.c_str());
		return false;
	}
	locator_.SetKnown(state_.knownServers);
	bool changed = false;
	if (state_.deviceId.empty()) { state_.deviceId = NewDeviceId(); changed = true; }
	if (state_.firmware.empty()) { state_.firmware = cfg_.firmware; changed = true; }
	if (state_.tag.empty() && !cfg_.tag.empty()) { state_.tag = cfg_.tag; changed = true; }
	return !changed || SaveState();
}

// Copies the device state into the embedded store (without writing the executable).
void IotDevice::FillStore() {
	mj::Value& s = store_.state;
	s["device_id"] = state_.deviceId;
	s["tag"] = state_.tag;
	s["firmware"] = state_.firmware;
	mj::Value params;
	s["params"] = mj::Value::parse(state_.paramsJson, params) && params.isObject() ? params : mj::Value::MakeObject();
	mj::Value known = mj::Value::MakeArray();
	for (const auto& k : state_.knownServers) known.push(k);
	s["known_servers"] = known;
	mj::Value plugins = mj::Value::MakeArray();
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

// Writes all device data into the executable (no data files on disk).
bool IotDevice::SaveState() {
	FillStore();
	std::string err;
	if (!store_.Save(err)) {
		Log("cannot save embedded data: %s", err.c_str());
		return false;
	}
	return true;
}

// Migrates an old-style state file (+ its .plugins folder and .firmware.bin) and deletes them.
bool IotDevice::ImportState(const std::string& file, std::string& err) {
	auto kvs = ReadKeyValueFile(file);
	if (kvs.empty()) { err = "cannot read " + file; return false; }
	namespace fs = std::filesystem;
	state_.plugins.clear();
	state_.knownServers.clear();
	for (const auto& kv : kvs) {
		if (kv.first == "device_id") state_.deviceId = kv.second;
		else if (kv.first == "tag") state_.tag = kv.second;
		else if (kv.first == "firmware") state_.firmware = kv.second;
		else if (kv.first == "known_servers") AddServers(state_.knownServers, kv.second);
		else if (kv.first == "params") { mj::Value p; if (mj::Value::parse(kv.second, p) && p.isObject()) state_.paramsJson = p.dump(); }
		else if (kv.first == "plugins") {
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
	fwIn.close();
	if (!SaveState()) { err = "cannot write embedded data"; return false; }
	std::error_code ec;
	fs::remove(fs::u8path(file), ec);
	fs::remove(fs::u8path(file + ".firmware.bin"), ec);
	fs::remove_all(fs::u8path(file + ".plugins"), ec);
	std::printf("imported %s (device %s, %zu plugin(s)) into the executable and removed the old files\n",
		file.c_str(), state_.deviceId.c_str(), state_.plugins.size());
	return true;
}

mj::Value IotDevice::UpgradeMethods() {
	mj::Value arr = mj::Value::MakeArray();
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

void IotDevice::SleepSeconds(int seconds) const {
	for (int i = 0; i < seconds * 10 && !s_stop; ++i)
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
}

void IotDevice::SampleSensors(double& voltage, double& current) const {
	static std::mt19937 gen{ std::random_device{}() };
	std::normal_distribution<double> noise(0.0, 1.0);
	double t = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
	voltage = 12.0 + 0.25 * std::sin(t / 30.0) + 0.03 * noise(gen);
	current = 0.32 + 0.05 * std::sin(t / 7.0) + 0.01 * noise(gen) + (busy_ ? 0.18 : 0.0);
	voltage = std::round(voltage * 1000.0) / 1000.0;
	current = std::round(current * 1000.0) / 1000.0;
}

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
	if (raw && resp.status == 200) {
		raw->swap(resp.body);
		return true;
	}
	mj::Value v;
	if (!mj::Value::parse(resp.body, v) || !v["ok"].asBool()) {
		Log("%s %s: HTTP %d %s", method.c_str(), action.c_str(), resp.status, v["error"].asString().c_str());
		return false;
	}
	if (json) *json = std::move(v);
	return true;
}

bool IotDevice::Discover() {
	iot::discovery::PingInfo info;
	if (!locator_.Locate(info, lastFailed_)) return false;
	server_ = info.url;
	lastFailed_.clear();
	failures_ = 0;
	pollInterval_ = info.pollInterval;
	Log("connected to server '%s' (%s)", info.server.c_str(), info.url.c_str());
	if (locator_.Known() != state_.knownServers) {
		state_.knownServers = locator_.Known();
		SaveState();
	}
	return true;
}

bool IotDevice::Heartbeat() {
	double voltage, current;
	SampleSensors(voltage, current);
	iot::http::Url u;
	std::string localIp;
	if (iot::http::ParseUrl(server_, u)) localIp = iot::http::LocalAddressTowards(u.host, u.port);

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
	std::vector<std::string> alarms = EvaluateAlarms(voltage, current);
	mj::Value params, alarmArr = mj::Value::MakeArray();
	if (mj::Value::parse(state_.paramsJson, params)) body["params"] = params;
	for (const auto& a : alarms) alarmArr.push(a);
	body["alarms"] = alarmArr;

	mj::Value resp;
	if (!Api("POST", "heartbeat", std::string(), body.dump(), &resp)) return false;

	std::string tag = resp["tag"].asString();
	if (!tag.empty() && tag != state_.tag) {
		state_.tag = tag;
		SaveState();
		Log("tag changed by manager: %s", tag.c_str());
	}
	pollInterval_ = static_cast<int>(std::max<long long>(1, resp["poll_interval"].asInt(pollInterval_)));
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
	// executable firmware: report completion after the restart into the new program
	const mj::Value pending = store_.state["pending_report"];
	if (pending.isObject()) {
		ReportProgress(pending["command_id"].asInt(), "installed", 100, pending["message"].asString(), pending["version"].asString());
		store_.state["pending_report"] = mj::Value();
		SaveState();
	}
	if (resp["console"].asBool() && !consoleActive_) StartConsole();
	for (const auto& cmd : resp["commands"].items()) {
		HandleCommand(cmd);
		if (uninstalled_ || s_stop) break;
	}
	return true;
}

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

void IotDevice::SendProgress(const mj::Value& body) {
	for (int attempt = 0; attempt < 3 && !s_stop; ++attempt) {
		if (Api("POST", "progress", std::string(), body.dump(), nullptr)) return;
		std::this_thread::sleep_for(std::chrono::milliseconds(500));
	}
}

void IotDevice::HandleCommand(const mj::Value& cmd) {
	long long id = cmd["id"].asInt();
	std::string type = cmd["type"].asString();
	Log("command #%lld: %s", id, type.c_str());
	if (type == "upgrade") DoUpgrade(id, cmd["firmware"], cmd["params"], cmd["method"].asString());
	else if (type == "uninstall") DoUninstall(id);
	else if (type == "install_plugin") DoInstallPlugin(id, cmd["plugin"]);
	else if (type == "remove_plugin") DoRemovePlugin(id, cmd["plugin"]["name"].asString());
	else Log("unknown command type '%s' ignored", type.c_str());
}

bool IotDevice::Download(const std::string& action, long long id, long long size, std::string& image,
						 const std::function<void(int, size_t)>& onProgress) {
	image.clear();
	image.reserve(static_cast<size_t>(size));
	const long long chunk = std::max<long long>(4096, std::min<long long>(64 * 1024, size / 20));
	int lastPct = -1;
	while (static_cast<long long>(image.size()) < size && !s_stop) {
		std::string part;
		std::string q = "id=" + std::to_string(id) + "&offset=" + std::to_string(image.size()) +
						"&length=" + std::to_string(chunk);
		bool ok = false;
		for (int attempt = 0; attempt < 3 && !ok && !s_stop; ++attempt) {
			ok = Api("GET", action, q, std::string(), nullptr, &part) && !part.empty();
			if (!ok) {
				std::this_thread::sleep_for(std::chrono::seconds(1));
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

void IotDevice::DoInstallPlugin(long long commandId, const mj::Value& p) {
	const std::string name = p["name"].asString();
	const std::string version = p["version"].asString();
	const std::string platform = p["platform"].asString();
	const long long id = p["id"].asInt();
	const long long size = p["size"].asInt();
	const uint32_t expectedCrc = static_cast<uint32_t>(p["crc32"].asInt());

	if (!PluginHost::ValidName(name) || id <= 0 || size <= 0) {
		ReportPluginProgress(commandId, PluginHost::ValidName(name) ? name : "invalid", version, "failed", 0, "invalid plugin descriptor");
		return;
	}
	if (!PluginHost::PlatformMatches(platform)) {
		ReportPluginProgress(commandId, name, version, "failed", 0,
			"plugin is built for " + platform + ", this device is " + PluginHost::HostPlatform());
		return;
	}
	busy_ = true;
	ReportPluginProgress(commandId, name, version, "downloading", 0, "downloading " + name + " " + version);
	std::string image;
	int lastPct = 0;
	bool ok = Download("plugin_chunk", id, size, image, [&](int pct, size_t got) {
		lastPct = pct;
		ReportPluginProgress(commandId, name, version, "downloading", pct, std::to_string(got) + "/" + std::to_string(size) + " bytes");
	});
	if (s_stop) { busy_ = false; return; }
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
	ReportPluginProgress(commandId, name, version, "installing", 50, "loading plugin");
	std::string err;
	if (!plugins_->Install(name, version, image, err)) {
		ReportPluginProgress(commandId, name, version, "failed", 0, err);
		busy_ = false;
		return;
	}
	state_.plugins = plugins_->Records();
	SaveState();
	ReportPluginProgress(commandId, name, version, "running", 100, "plugin " + name + " " + version + " running");
	busy_ = false;
}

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
std::vector<std::string> IotDevice::EvaluateAlarms(double voltage, double current) {
	mj::Value p;
	mj::Value::parse(state_.paramsJson, p);
	struct Rule { const char* key; const char* alarm; double value; bool low; const char* unit; };
	const Rule rules[] = {
		{ "low_voltage_limit", "LOW_VOLTAGE", voltage, true, "V" },
		{ "high_voltage_limit", "HIGH_VOLTAGE", voltage, false, "V" },
		{ "low_current_limit", "LOW_CURRENT", current, true, "A" },
		{ "high_current_limit", "HIGH_CURRENT", current, false, "A" },
	};
	std::vector<std::string> active;
	for (const auto& r : rules) {
		if (!p.has(r.key) || !p[r.key].isNumber()) continue;
		double limit = p[r.key].asDouble();
		bool on = r.low ? r.value < limit : r.value > limit;
		bool was = std::find(alarms_.begin(), alarms_.end(), r.alarm) != alarms_.end();
		if (on) active.push_back(r.alarm);
		if (on && !was) Log("ALARM %s: %.3f %s %s limit %.3f %s", r.alarm, r.value, r.unit, r.low ? "below" : "above", limit, r.unit);
		if (!on && was) Log("alarm cleared: %s (%.3f %s)", r.alarm, r.value, r.unit);
	}
	alarms_ = active;
	return active;
}

void IotDevice::DoUpgrade(long long commandId, const mj::Value& fw, const mj::Value& params, std::string method) {
	const long long fwId = fw["id"].asInt();
	const long long size = fw["size"].asInt();
	const uint32_t expectedCrc = static_cast<uint32_t>(fw["crc32"].asInt());
	const std::string version = fw["version"].asString();
	if (method.empty()) method = "flash";

	if (fwId <= 0 || size <= 0 || version.empty()) {
		ReportProgress(commandId, "failed", 0, "invalid firmware descriptor");
		return;
	}
	bool supported = false, executable = false;
	for (const auto& m : UpgradeMethods().items())
		if (m["id"].asString() == method) { supported = true; executable = m["executable"].asBool(); }
	if (!supported) {
		ReportProgress(commandId, "failed", 0, "upgrade method '" + method + "' is not supported on " + PluginHost::HostPlatform());
		return;
	}
	busy_ = true;
	Log("firmware upgrade to %s using method '%s'", version.c_str(), method.c_str());

	// 1) download in chunks, reporting progress
	std::string image;
	int lastPct = 0;
	ReportProgress(commandId, "downloading", 0, "downloading " + version);
	bool downloaded = Download("fw_chunk", fwId, size, image, [&](int pct, size_t got) {
		lastPct = pct;
		ReportProgress(commandId, "downloading", pct, std::to_string(got) + "/" + std::to_string(size) + " bytes");
	});
	if (s_stop) { busy_ = false; return; }
	if (!downloaded) {
		ReportProgress(commandId, "failed", lastPct, "download failed");
		busy_ = false;
		return;
	}

	// 2) verify
	ReportProgress(commandId, "verifying", 100, "checking CRC32");
	uint32_t crc = Crc32(image);
	if (static_cast<long long>(image.size()) != size || crc != expectedCrc) {
		ReportProgress(commandId, "failed", 0, "CRC mismatch");
		busy_ = false;
		return;
	}

	// firmware parameters take effect together with the new firmware
	const std::string oldFirmware = state_.firmware, oldParams = state_.paramsJson;
	std::string applied;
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
	auto fail = [&](const std::string& why) {
		state_.firmware = oldFirmware;
		state_.paramsJson = oldParams;
		ReportProgress(commandId, "failed", 0, why);
		busy_ = false;
	};

	if (executable) {
		// 3a) executable firmware: replace the client program, keep the embedded data, restart into it
		std::string platform = iot::DetectBinaryPlatform(image);
		if (platform.empty() || !iot::BinaryPlatformMatches(platform, PluginHost::HostPlatform())) {
			fail("firmware is not a client executable for " + PluginHost::HostPlatform() +
				(platform.empty() ? std::string(" (not an executable)") : " (built for " + platform + ")"));
			return;
		}
		ReportProgress(commandId, "installing", 50, "writing new executable (" + std::string(EmbeddedStore::MethodDescription()) + ")");
		applyFirmware();
		mj::Value pending = mj::Value::MakeObject();
		pending["command_id"] = commandId;
		pending["version"] = version;
		pending["message"] = "firmware " + version + " installed via " + method + (applied.empty() ? "" : " (" + applied + ")");
		store_.state["pending_report"] = pending;
		FillStore();
		std::string err;
		if (!store_.ReplaceProgram(image, err)) {
			store_.state["pending_report"] = mj::Value();
			fail("cannot replace executable: " + err);
			return;
		}
		if (!applied.empty()) Log("firmware parameters applied: %s", applied.c_str());
		ReportProgress(commandId, "restarting", 100, "restarting into firmware " + version);
		restartRequested_ = true;
		busy_ = false;
		return;
	}

	// 3b) image firmware: write it into the embedded flash (single bank or A/B)
	mj::Value& flash = store_.state["flash"];
	if (!flash.isObject()) flash = mj::Value::MakeObject();
	const std::string active = flash["active"].asString("A");
	const std::string bank = method == "ab" ? (active == "A" ? "B" : "A") : active;
	const size_t steps = 10;
	for (size_t i = 0; i < steps && !s_stop; ++i) {
		std::this_thread::sleep_for(std::chrono::milliseconds(300));
		ReportProgress(commandId, "installing", static_cast<int>((i + 1) * 90 / steps), "writing bank " + bank);
	}
	mj::Value info = mj::Value::MakeObject();
	info["version"] = version;
	info["size"] = size;
	info["crc32"] = static_cast<long long>(crc);
	store_.blobs["fw:" + bank] = image;
	flash["banks"][bank] = info;
	std::string err;
	if (method == "ab") {
		// write the inactive bank first, self-test it, then switch
		if (!SaveState() || !store_.VerifyBlob("fw:" + bank, crc, err)) {
			fail("A/B self-test of bank " + bank + " failed, staying on bank " + active + (err.empty() ? "" : ": " + err));
			return;
		}
		ReportProgress(commandId, "installing", 95, "bank " + bank + " verified, switching from bank " + active);
	}
	flash["active"] = bank;
	applyFirmware();
	if (!SaveState()) {
		fail("cannot write firmware into the executable");
		return;
	}
	if (!applied.empty()) Log("firmware parameters applied: %s", applied.c_str());
	std::string note = method == "ab" ? " (bank " + bank + " active, previous image kept in bank " + active + ")" : " (bank " + bank + ")";
	ReportProgress(commandId, "installed", 100, "firmware " + version + " installed" + note + (applied.empty() ? "" : " (" + applied + ")"), version);
	busy_ = false;
}

void IotDevice::DoUninstall(long long commandId) {
	ReportProgress(commandId, "uninstalling", 50, "erasing device data");
	if (plugins_) plugins_->UnloadAll();
	std::string err;
	if (!store_.Erase(err)) Log("erase failed: %s", err.c_str());
	ReportProgress(commandId, "uninstalled", 100, "device uninstalled (embedded data erased)");
	uninstalled_ = true;
}

int IotDevice::Run() {
	EmbeddedStore::CleanupLeftovers();
	PluginHost::CleanupStale();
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
	if (cfg_.servers.empty() && state_.knownServers.empty() && bootstrapCount_ == 0 && !cfg_.autoScan) {
		std::fprintf(stderr, "No servers configured and automatic scan disabled.\n");
		return 2;
	}
	Log("device data embedded in %s (%zu bytes)", EmbeddedStore::ExecutablePath().c_str(), store_.DataSize());
	plugins_ = std::make_unique<PluginHost>(state_.deviceId);
	plugins_->LoadAll(state_.plugins);
	const mj::Value report = plugins_->Report();   // keep the temporary alive for the loop
	for (const auto& p : report.items())
		Log("plugin %s %s: %s %s", p["name"].asString().c_str(), p["version"].asString().c_str(),
			p["status"].asString().c_str(), p["message"].asString().c_str());

	int backoff = 2;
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
	consoleActive_ = false;
	if (consoleThread_.joinable()) consoleThread_.join();
	if (plugins_) plugins_->UnloadAll();
	int rc = 0;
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

void IotDevice::StartConsole() {
	if (consoleThread_.joinable()) consoleThread_.join();   // previous session already ended
	consoleActive_ = true;
	Log("console session opened by manager");
	consoleThread_ = std::thread([this] { ConsoleLoop(); });
}

// Streams console lines to the server and runs console commands while a manager watches.
void IotDevice::ConsoleLoop() {
	uint64_t latest = Console().Latest();
	uint64_t last = latest > 100 ? latest - 100 : 0;          // send recent history first
	while (!s_stop && consoleActive_) {
		Snapshot s;
		{
			std::lock_guard<std::mutex> lock(snapMutex_);
			s = snap_;
		}
		if (s.server.empty()) {
			std::this_thread::sleep_for(std::chrono::seconds(1));
			continue;
		}
		uint64_t before = last;
		mj::Value lines = mj::Value::MakeArray();
		for (const auto& l : Console().Since(last)) lines.push(l);
		mj::Value body = mj::Value::MakeObject();
		body["device_id"] = s.deviceId;
		body["lines"] = lines;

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
		if (!v["active"].asBool()) break;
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
std::vector<std::string> IotDevice::ConsoleCommand(const std::string& line, const Snapshot& s) {
	std::istringstream in(line);
	std::string cmd, arg;
	in >> cmd;
	std::getline(in, arg);
	arg = Trim(arg);
	for (char& ch : cmd) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
	long long up = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - startTime_).count();
	std::vector<std::string> out;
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
		std::string a;
		for (const auto& x : s.alarms) a += (a.empty() ? "" : ", ") + x;
		out.push_back("alarms    : " + (a.empty() ? std::string("none") : a));
		out.push_back("storage   : " + std::to_string(s.embeddedBytes) + " bytes embedded in the executable (no data files)");
	} else if (cmd == "flash") {
		mj::Value f;
		mj::Value::parse(s.flashJson, f);
		if (!f.isObject() || f["banks"].size() == 0) out.push_back("flash: no firmware image stored (factory firmware " + s.firmware + ")");
		for (const auto& b : f["banks"].members())
			out.push_back("bank " + b.first + (b.first == f["active"].asString("A") ? " (active)" : "         ") + " : " +
				b.second["version"].asString() + ", " + b.second["size"].asString() + " bytes, crc32 " + b.second["crc32"].asString());
		out.push_back("upgrade methods on " + PluginHost::HostPlatform() + ":");
		for (const auto& m : UpgradeMethods().items()) out.push_back("  " + m["id"].asString() + " - " + m["name"].asString());
	} else if (cmd == "sensors") {
		mj::Value p;
		mj::Value::parse(s.paramsJson, p);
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
		int n = arg.empty() ? 20 : std::max(1, std::min(200, std::atoi(arg.c_str())));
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

int main(int argc, char* argv[]) {
	if (argc >= 4 && std::string(argv[1]) == "--reap") return EmbeddedStore::RunReaper(argv[2], argv[3]);
	for (int i = 1; i < argc; ++i) {
		std::string a = argv[i];
		if (a == "--clone" && i + 1 < argc) {
			std::string err;
			if (!EmbeddedStore::Clone(argv[i + 1], err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 2; }
			std::printf("new device written to %s\n", argv[i + 1]);
			return 0;
		}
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
	ClientConfig cfg;
	std::string configFile = "client.conf";
	bool explicitConfig = false;
	for (int i = 1; i < argc; ++i) {
		std::string a = argv[i];
		if (a == "--config" && i + 1 < argc) { configFile = argv[++i]; explicitConfig = true; }
		else if (a == "--help" || a == "-h") { PrintUsage(); return 0; }
	}
	{
		std::ifstream probe(configFile);
		if (probe) {
			for (const auto& kv : ReadKeyValueFile(configFile)) ApplyConfigKey(cfg, kv.first, kv.second);
		} else if (explicitConfig) {
			std::fprintf(stderr, "Cannot open config file '%s'.\n", configFile.c_str());
			return 2;
		}
	}
	std::vector<std::string> cliServers;
	for (int i = 1; i < argc; ++i) {
		std::string a = argv[i];
		auto next = [&](std::string& dst) { if (i + 1 < argc) dst = argv[++i]; };
		std::string v;
		if (a == "--config") ++i;
		else if (a == "--server") { next(v); AddServers(cliServers, v); }
		else if (a == "--key") next(cfg.deviceKey);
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

	std::signal(SIGINT, OnSignal);
	std::signal(SIGTERM, OnSignal);
#ifdef SIGPIPE
	std::signal(SIGPIPE, SIG_IGN);
#endif
	std::vector<std::string> args(argv, argv + argc);
	IotDevice device(cfg, args);
	return device.Run();
}
