// ManagerClient.h : talks to the broadcast servers (discovery, failover, manager API).
// Not thread-safe: use from a single worker thread.
#pragma once

#include <string>
#include <vector>

#include "../Common/IotDiscovery.h"
#include "../Common/MiniJson.h"

struct PluginState {
    std::string name;
    std::string version;
    std::string status;         // pending | downloading | verifying | installing | running | error | failed | removing
    int progress = 0;
    std::string message;
    std::string telemetryJson;  // JSON object reported by the plugin

    bool Busy() const {
        return status == "pending" || status == "downloading" || status == "verifying" ||
               status == "installing" || status == "removing";
    }
    static std::vector<PluginState> FromJson(const mj::Value& arr);
    static std::string ToJson(const std::vector<PluginState>& list);
};

struct DeviceInfo {
	std::string deviceId;
	bool online = false;
	std::string ip;
	std::string localIp;
	std::string tag;
	std::string platform;
	std::string firmware;
	std::string fwStatus;
	int fwProgress = 0;
	std::string fwMessage;
	double voltage = 0.0;
	double current = 0.0;
	std::string state;
	long long lastSeen = 0;
	std::string lastServer;
	std::vector<PluginState> plugins;
	std::string paramsJson = "{}";           // firmware parameters applied on the device
	std::vector<std::string> alarms;           // e.g. LOW_VOLTAGE, LOW_CURRENT
};

class ManagerClient {
public:
	// servers: optional preferred URLs; discovery also uses known servers and a network scan.
	void Configure(const std::vector<std::string>& servers, const std::string& key, bool insecureTls);
	void SetKnownServers(const std::vector<std::string>& urls) { m_locator.SetKnown(urls); }
	const std::vector<std::string>& KnownServers() const { return m_locator.Known(); }
	void SetDiscoveryLog(iot::discovery::ServerLocator::LogFn fn) { m_locator.SetLog(std::move(fn)); }
	void ForceScan() { m_locator.ForceScanNextTime(); }
	void Disconnect() { m_server.clear(); m_serverName.clear(); }

	// Finds a reachable server automatically if not connected yet.
	bool EnsureConnected(std::string& err);
	bool IsConnected() const { return !m_server.empty(); }
	const std::string& ServerUrl() const { return m_server; }
	const std::string& ServerName() const { return m_serverName; }

	bool GetDevices(std::vector<DeviceInfo>& out, std::string& err);
	bool UploadFirmware(const std::string& name, const std::string& version, const std::string& data,
						long long& firmwareId, std::string& err);
	// params: optional firmware parameters object, e.g. {"low_voltage_limit":11.5}
	bool Upgrade(const std::vector<std::string>& ids, long long firmwareId, const mj::Value& params, int& queued, std::string& err);
	bool Uninstall(const std::vector<std::string>& ids, int& queued, std::string& err);
	bool UploadPlugin(const std::string& name, const std::string& version, const std::string& platform,
					  const std::string& data, long long& pluginId, std::string& err);
	bool InstallPlugin(const std::vector<std::string>& ids, long long pluginId, int& queued, std::string& err);
	bool RemovePlugin(const std::vector<std::string>& ids, const std::string& name, int& queued, std::string& err);
	bool SetTag(const std::string& id, const std::string& tag, std::string& err);

	// simulated device console
	struct ConsoleLine { long long id = 0; std::string text; };
	bool ConsoleOpen(const std::string& id, long long& lastId, std::string& err);
	bool ConsoleRead(const std::string& id, long long after, std::vector<ConsoleLine>& lines, bool& online, std::string& err);
	bool ConsoleSend(const std::string& id, const std::string& command, std::string& err);
	bool DeleteDevice(const std::string& id, std::string& err);

private:
	bool Discover(std::string& err);
	bool Call(const std::string& method, const std::string& action, const std::string& query,
			  const std::string& body, const std::string& contentType, int timeoutMs,
			  mj::Value& out, std::string& err);

	iot::discovery::ServerLocator m_locator;
	std::string m_key;
	bool m_insecure = false;
	std::string m_server;
	std::string m_serverName;
	std::string m_lastFailed;
};
