// ManagerClient.h : talks to the broadcast servers (discovery, failover, manager API).
// Not thread-safe: use from a single worker thread.
// All calls are blocking HTTP(S) requests, so never call them from the UI thread.
// Every request goes to the PHP broadcast server (server.php) as "?action=<name>" and is
// authenticated with the manager key in the X-Api-Key header.
#pragma once

#include <string>
#include <vector>

#include "../Common/IotDiscovery.h"
#include "../Common/MiniJson.h"

// State of one plugin installed (or being installed/removed) on a device, as reported by the
// server in the "plugins" array of the devices list. Also stored in LocalDb as JSON.
struct PluginState {
    std::string name;           // plugin name; unique per device (entries with an empty name are dropped)
    std::string version;        // plugin version string as uploaded by the manager
    std::string status;         // pending | downloading | verifying | installing | running | error | failed | removing
    int progress = 0;           // progress of the current operation in percent (0-100)
    std::string message;        // last human-readable status/error message from the device
    std::string telemetryJson;  // JSON object reported by the plugin

    // Returns true while an install/remove operation is still in progress on the device
    // (i.e. the status is a transitional one, not running/error/failed).
    bool Busy() const {
        return status == "pending" || status == "downloading" || status == "verifying" ||
               status == "installing" || status == "removing";
    }
    // Parses a JSON array of plugin objects (server/LocalDb format) into a list.
    // arr: JSON array; non-array values or entries without a name yield no items. Never fails.
    static std::vector<PluginState> FromJson(const mj::Value& arr);
    // Serializes a plugin list back to a JSON array string (inverse of FromJson); used by LocalDb.
    // Invalid telemetryJson is written as an empty object.
    static std::string ToJson(const std::vector<PluginState>& list);
};

// One firmware upgrade method a device supports (reported by the device in "upgrade_methods").
struct UpgradeMethod {
    std::string id;            // flash | ab | exe-swap | exec-replace ... (sent back to the server in Upgrade)
    std::string name;          // human-readable description shown in the Upgrade dialog
    bool executable = false;   // firmware file must be a client executable for the device platform
};

// Snapshot of one device as returned by the server's "devices" action (or loaded from LocalDb
// when offline). Filled by ManagerClient::GetDevices / LocalDb::LoadDevices; plain data, no locking.
struct DeviceInfo {
	std::string deviceId;      // unique device identifier (primary key everywhere)
	bool online = false;       // true if the device sent a heartbeat recently (decided by the server)
	std::string ip;            // public/remote IP address the server sees the device connecting from
	std::string localIp;       // IP address the device reports for its own network interface
	std::string tag;           // free-text label set by the manager (SetTag)
	std::string platform;      // device OS/CPU, e.g. windows-x64, linux-x64; empty if unknown
	std::string firmware;      // currently installed firmware version
	std::string fwStatus;      // state of the last firmware job (e.g. pending/downloading/done/failed)
	int fwProgress = 0;        // firmware job progress in percent (0-100)
	std::string fwMessage;     // last firmware job message/error from the device
	double voltage = 0.0;      // last measured supply voltage in volts
	double current = 0.0;      // last measured current in amperes
	std::string state;         // device-reported run state text
	long long lastSeen = 0;    // time of the last heartbeat (Unix seconds, server clock)
	std::string lastServer;    // name of the broadcast server that received the last heartbeat
	std::vector<PluginState> plugins;          // plugins installed on the device
	std::string paramsJson = "{}";           // firmware parameters applied on the device
	std::vector<std::string> alarms;           // e.g. LOW_VOLTAGE, LOW_CURRENT
	std::vector<UpgradeMethod> upgradeMethods; // reported by the device (depends on its platform)
};

// Client for the manager API of the broadcast servers. Finds a reachable server through
// iot::discovery::ServerLocator and transparently fails over to another one when the current
// server stops answering. All public request methods follow the same convention: they block,
// return true on success, and on failure return false with a readable message in err.
// Not thread-safe: each worker thread (main refresh worker, every console window) owns its own instance.
class ManagerClient {
public:
	// Sets the server list, manager key and TLS mode, and drops the current connection so the next
	// request rediscovers a server. No network I/O happens here.
	// servers: optional preferred URLs; discovery also uses known servers and a network scan.
	// key: manager key (MANAGER_KEY in server.php), sent as X-Api-Key with every request.
	// insecureTls: true to accept self-signed/invalid HTTPS certificates (also used for scanning).
	void Configure(const std::vector<std::string>& servers, const std::string& key, bool insecureTls);
	// Replaces the list of servers learned earlier (e.g. persisted in LocalDb) that discovery tries
	// after the configured ones.
	void SetKnownServers(const std::vector<std::string>& urls) { m_locator.SetKnown(urls); }
	// Returns the known-server list, including servers the locator learned during discovery,
	// so the caller can persist it.
	const std::vector<std::string>& KnownServers() const { return m_locator.Known(); }
	// Installs a callback that receives discovery progress messages (called on the thread that
	// performs the request, i.e. the worker thread).
	void SetDiscoveryLog(iot::discovery::ServerLocator::LogFn fn) { m_locator.SetLog(std::move(fn)); }
	// Makes the next discovery run a full network scan even if a known server answers.
	void ForceScan() { m_locator.ForceScanNextTime(); }
	// Forgets the current server (no network I/O); the next request triggers discovery again.
	void Disconnect() { m_server.clear(); m_serverName.clear(); }

	// Finds a reachable server automatically if not connected yet.
	// Returns true if a server is (now) selected; false with err set if discovery found none.
	// May block for a long time while scanning the network.
	bool EnsureConnected(std::string& err);
	// True if a server is currently selected (it is not pinged, so it may have died since).
	bool IsConnected() const { return !m_server.empty(); }
	// Base URL of the selected server, empty when not connected.
	const std::string& ServerUrl() const { return m_server; }
	// Display name the selected server reported in its ping reply, empty when not connected.
	const std::string& ServerName() const { return m_serverName; }

	// Downloads the full device list ("devices" action, 8 s timeout).
	// out: replaced with the devices on success (left untouched on failure).
	// Returns false with err set on network/auth/server errors.
	bool GetDevices(std::vector<DeviceInfo>& out, std::string& err);
	// Uploads a firmware file to the server ("upload_firmware", raw octet-stream body, 120 s timeout).
	// name/version: stored with the firmware; data: the complete file contents (binary).
	// firmwareId: receives the server-assigned id to pass to Upgrade.
	// Returns true only if the server returned a positive id.
	bool UploadFirmware(const std::string& name, const std::string& version, const std::string& data,
						long long& firmwareId, std::string& err);
	// Queues a firmware upgrade on the given devices ("upgrade" action).
	// ids: target device ids; firmwareId: id returned by UploadFirmware;
	// method: UpgradeMethod::id to use, or empty to let the device use its default.
	// params: optional firmware parameters object, e.g. {"low_voltage_limit":11.5}
	// (only sent if it is a non-empty object).
	// queued: receives how many devices the server actually queued the job for.
	bool Upgrade(const std::vector<std::string>& ids, long long firmwareId, const std::string& method,
				 const mj::Value& params, int& queued, std::string& err);
	// Queues a firmware uninstall job on the given devices ("uninstall" action).
	// queued: receives how many devices were queued. Returns false with err on failure.
	bool Uninstall(const std::vector<std::string>& ids, int& queued, std::string& err);
	// Uploads a plugin package ("upload_plugin", octet-stream body, 120 s timeout).
	// platform: device platform the package is built for; data: complete package bytes.
	// pluginId: receives the server-assigned id; returns true only if it is positive.
	bool UploadPlugin(const std::string& name, const std::string& version, const std::string& platform,
					  const std::string& data, long long& pluginId, std::string& err);
	// Queues installation of an uploaded plugin (pluginId from UploadPlugin) on the given devices.
	// queued: receives how many devices were queued.
	bool InstallPlugin(const std::vector<std::string>& ids, long long pluginId, int& queued, std::string& err);
	// Queues removal of the plugin called name from the given devices.
	// queued: receives how many devices were queued.
	bool RemovePlugin(const std::vector<std::string>& ids, const std::string& name, int& queued, std::string& err);
	// Sets (or clears, with an empty string) the free-text tag of one device.
	bool SetTag(const std::string& id, const std::string& tag, std::string& err);

	// simulated device console
	// One console output line stored on the server; id increases monotonically per device and is
	// used as the read cursor ("after") for ConsoleRead.
	struct ConsoleLine { long long id = 0; std::string text; };
	// Opens (or re-opens) a console session for device id so the device starts streaming output on
	// its next heartbeat. lastId: receives the id of the newest line already stored on the server.
	bool ConsoleOpen(const std::string& id, long long& lastId, std::string& err);
	// Fetches console lines of device id with line id > after.
	// lines: replaced with the new lines (oldest first); online: receives whether the device is online.
	// Returns false with err on failure (lines/online are then unchanged).
	bool ConsoleRead(const std::string& id, long long after, std::vector<ConsoleLine>& lines, bool& online, std::string& err);
	// Queues one console command line for device id; the device picks it up on its next poll.
	bool ConsoleSend(const std::string& id, const std::string& command, std::string& err);
	// Asks the server to delete device id from its device list ("delete_device" action).
	bool DeleteDevice(const std::string& id, std::string& err);

private:
	// Drops the current server and asks the locator for a reachable one, skipping m_lastFailed.
	// On success stores its URL/name in m_server/m_serverName and returns true; otherwise
	// returns false with a "still searching" message in err. Blocking.
	bool Discover(std::string& err);
	// Performs one API request with automatic failover (up to two attempts on different servers).
	// method: "GET"/"POST"; action: server action name; query: extra URL-encoded query string
	// (without '?'), may be empty; body/contentType: request body and its MIME type (both may be
	// empty); timeoutMs: per-attempt timeout in milliseconds.
	// out: receives the parsed JSON reply. Returns true only if the reply has "ok": true;
	// otherwise false with err from the transport, HTTP status or the server's "error" field.
	bool Call(const std::string& method, const std::string& action, const std::string& query,
			  const std::string& body, const std::string& contentType, int timeoutMs,
			  mj::Value& out, std::string& err);

	iot::discovery::ServerLocator m_locator;   // finds servers: configured list, known list, then LAN scan
	std::string m_key;                         // manager key sent as X-Api-Key (set by Configure)
	bool m_insecure = false;                   // accept invalid TLS certificates (set by Configure)
	std::string m_server;                      // base URL of the current server; empty = not connected
	std::string m_serverName;                  // name the current server reported when pinged
	std::string m_lastFailed;                  // URL of the server that failed last; discovery tries others first
};
