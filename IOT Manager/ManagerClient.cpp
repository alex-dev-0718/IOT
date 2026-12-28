// ManagerClient.cpp : see ManagerClient.h
#include "pch.h"
#include "ManagerClient.h"

#include "../Common/IotHttp.h"

// Stores key/TLS settings and server list, then disconnects (no network I/O).
void ManagerClient::Configure(const std::vector<std::string>& servers, const std::string& key, bool insecureTls)
{
	m_key = key;
	m_insecure = insecureTls;
	iot::discovery::ScanOptions scan;   // LAN scan must use the same TLS leniency as normal requests
	scan.insecureTls = insecureTls;
	m_locator.SetScanOptions(scan);
	m_locator.SetConfigured(servers);
	Disconnect();
}

// Picks a new reachable server via the locator, avoiding m_lastFailed. Blocking.
bool ManagerClient::Discover(std::string& err)
{
	Disconnect();
	iot::discovery::PingInfo info;   // URL and name of the server that answered the ping
	if (!m_locator.Locate(info, m_lastFailed)) {
		err = "searching for a broadcast server (none found yet on configured/known servers or the local network)";
		return false;
	}
	m_server = info.url;
	m_serverName = info.server;
	m_lastFailed.clear();   // a server works again, so no server needs to be avoided any more
	return true;
}

// Returns true if already connected, otherwise runs discovery.
bool ManagerClient::EnsureConnected(std::string& err)
{
	return IsConnected() || Discover(err);
}

// Sends one authenticated API request with failover; see the header for the contract.
bool ManagerClient::Call(const std::string& method, const std::string& action, const std::string& query,
						 const std::string& body, const std::string& contentType, int timeoutMs,
						 mj::Value& out, std::string& err)
{
	// Two attempts: if the current server dies, rediscover and retry on the next one.
	for (int attempt = 0; attempt < 2; ++attempt) {
		// Connect first (no-op when a server is already selected); give up if none can be found.
		if (!EnsureConnected(err)) return false;
		// Build the request: <server>?action=<action>&<query>, authenticated with the manager key.
		iot::http::Request req;
		req.method = method;
		req.url = iot::http::BuildActionUrl(m_server, action, query);
		req.body = body;
		req.timeoutMs = timeoutMs;
		req.insecureTls = m_insecure;
		req.headers.emplace_back("X-Api-Key", m_key);
		if (!contentType.empty()) req.headers.emplace_back("Content-Type", contentType);
		iot::http::Response resp;
		// Transport failure or 5xx means this server is unusable: remember it so discovery skips it,
		// drop the connection and retry on another server. err keeps the last error in case the
		// second attempt also fails (the loop then ends and returns false).
		if (!iot::http::Perform(req, resp) || resp.status >= 500) {
			err = resp.error.empty() ? "server error HTTP " + std::to_string(resp.status) : resp.error;
			m_lastFailed = m_server;
			Disconnect();
			continue;
		}
		// The errors below come from a working server, so retrying elsewhere would not help.
		// 401: wrong manager key (all servers share the same key, so no failover).
		if (resp.status == 401) {
			err = "manager key rejected by server '" + m_serverName +
				  "' - enter the key configured in server.php (MANAGER_KEY) and click Apply & Rescan";
			return false;
		}
		// Every API reply is a JSON object with "ok" and, on failure, "error".
		if (!mj::Value::parse(resp.body, out)) {
			err = "invalid response from server (HTTP " + std::to_string(resp.status) + ")";
			return false;
		}
		if (!out["ok"].asBool()) {
			err = out["error"].asString("request failed");
			return false;
		}
		return true;
	}
	return false;
}

// Fetches the device list and maps each JSON object to a DeviceInfo.
bool ManagerClient::GetDevices(std::vector<DeviceInfo>& list, std::string& err)
{
	mj::Value v;   // parsed reply: { ok, devices: [ {...}, ... ] }
	if (!Call("GET", "devices", std::string(), std::string(), std::string(), 8000, v, err)) return false;
	list.clear();
	// Missing JSON fields simply become empty/zero values.
	for (const auto& d : v["devices"].items()) {
		DeviceInfo info;
		info.deviceId = d["device_id"].asString();
		info.online = d["online"].asBool();
		info.ip = d["ip"].asString();
		info.localIp = d["local_ip"].asString();
		info.tag = d["tag"].asString();
		info.platform = d["platform"].asString();
		info.firmware = d["firmware"].asString();
		info.fwStatus = d["fw_status"].asString();
		info.fwProgress = static_cast<int>(d["fw_progress"].asInt());
		info.fwMessage = d["fw_message"].asString();
		info.voltage = d["voltage"].asDouble();
		info.current = d["current"].asDouble();
		info.state = d["state"].asString();
		info.lastSeen = d["last_seen"].asInt();
		info.lastServer = d["last_server"].asString();
		info.plugins = PluginState::FromJson(d["plugins"]);
		info.paramsJson = d["params"].isObject() ? d["params"].dump() : "{}";
		for (const auto& a : d["alarms"].items()) info.alarms.push_back(a.asString());
		for (const auto& m : d["upgrade_methods"].items())
			info.upgradeMethods.push_back({ m["id"].asString(), m["name"].asString(), m["executable"].asBool() });
		list.push_back(std::move(info));
	}
	return true;
}

// Uploads the firmware bytes as the request body; name/version go in the query string.
bool ManagerClient::UploadFirmware(const std::string& name, const std::string& version, const std::string& data,
								   long long& firmwareId, std::string& err)
{
	mj::Value v;
	// query string with the firmware metadata (the body is the raw file)
	std::string q = "name=" + iot::http::UrlEncode(name) + "&version=" + iot::http::UrlEncode(version);
	if (!Call("POST", "upload_firmware", q, data, "application/octet-stream", 120000, v, err)) return false;
	firmwareId = v["firmware_id"].asInt();
	return firmwareId > 0;
}

// Helper for the bulk device actions: adds ids as a "device_ids" JSON array to body (a copy of
// the caller's object with action-specific fields) and returns the serialized JSON text.
static std::string IdsBody(const std::vector<std::string>& ids, mj::Value body)
{
	mj::Value arr = mj::Value::MakeArray();
	for (const auto& id : ids) arr.push(id);
	body["device_ids"] = arr;
	return body.dump();
}

// Posts {firmware_id, method?, params?, device_ids} to "upgrade"; queued = size of the reply's "queued" list.
bool ManagerClient::Upgrade(const std::vector<std::string>& ids, long long firmwareId, const std::string& method,
							const mj::Value& params, int& queued, std::string& err)
{
	mj::Value body = mj::Value::MakeObject();   // request JSON; optional fields are omitted when empty
	body["firmware_id"] = firmwareId;
	if (!method.empty()) body["method"] = method;
	if (params.isObject() && params.size() > 0) body["params"] = params;
	mj::Value v;
	if (!Call("POST", "upgrade", std::string(), IdsBody(ids, body), "application/json", 10000, v, err)) return false;
	queued = static_cast<int>(v["queued"].size());
	return true;
}

// Posts {device_ids} to "uninstall"; queued = size of the reply's "queued" list.
bool ManagerClient::Uninstall(const std::vector<std::string>& ids, int& queued, std::string& err)
{
	mj::Value v;
	if (!Call("POST", "uninstall", std::string(), IdsBody(ids, mj::Value::MakeObject()), "application/json", 10000, v, err))
		return false;
	queued = static_cast<int>(v["queued"].size());
	return true;
}

// Uploads the plugin package bytes as the body; name/version/platform go in the query string.
bool ManagerClient::UploadPlugin(const std::string& name, const std::string& version, const std::string& platform,
                                 const std::string& data, long long& pluginId, std::string& err)
{
    mj::Value v;
    // query string with the plugin metadata (the body is the raw package)
    std::string q = "name=" + iot::http::UrlEncode(name) + "&version=" + iot::http::UrlEncode(version) +
                    "&platform=" + iot::http::UrlEncode(platform);
    if (!Call("POST", "upload_plugin", q, data, "application/octet-stream", 120000, v, err)) return false;
    pluginId = v["plugin_id"].asInt();
    return pluginId > 0;
}

// Posts {plugin_id, device_ids} to "install_plugin"; queued = size of the reply's "queued" list.
bool ManagerClient::InstallPlugin(const std::vector<std::string>& ids, long long pluginId, int& queued, std::string& err)
{
    mj::Value body = mj::Value::MakeObject();
    body["plugin_id"] = pluginId;
    mj::Value v;
    if (!Call("POST", "install_plugin", std::string(), IdsBody(ids, body), "application/json", 10000, v, err)) return false;
    queued = static_cast<int>(v["queued"].size());
    return true;
}

// Posts {name, device_ids} to "remove_plugin"; queued = size of the reply's "queued" list.
bool ManagerClient::RemovePlugin(const std::vector<std::string>& ids, const std::string& name, int& queued, std::string& err)
{
    mj::Value body = mj::Value::MakeObject();
    body["name"] = name;
    mj::Value v;
    if (!Call("POST", "remove_plugin", std::string(), IdsBody(ids, body), "application/json", 10000, v, err)) return false;
    queued = static_cast<int>(v["queued"].size());
    return true;
}

// Converts a JSON plugin array into PluginState items, skipping nameless entries.
std::vector<PluginState> PluginState::FromJson(const mj::Value& arr)
{
    std::vector<PluginState> out;
    for (const auto& p : arr.items()) {
        PluginState s;
        s.name = p["name"].asString();
        s.version = p["version"].asString();
        s.status = p["status"].asString();
        s.progress = static_cast<int>(p["progress"].asInt());
        s.message = p["message"].asString();
        s.telemetryJson = p["telemetry"].isObject() ? p["telemetry"].dump() : "{}";
        if (!s.name.empty()) out.push_back(std::move(s));
    }
    return out;
}

// Converts a plugin list to a JSON array string (same layout FromJson reads).
std::string PluginState::ToJson(const std::vector<PluginState>& list)
{
    mj::Value arr = mj::Value::MakeArray();
    for (const auto& s : list) {
        mj::Value o = mj::Value::MakeObject();
        o["name"] = s.name;
        o["version"] = s.version;
        o["status"] = s.status;
        o["progress"] = s.progress;
        o["message"] = s.message;
        mj::Value t;   // telemetry re-parsed so it is embedded as an object, not as a string
        o["telemetry"] = mj::Value::parse(s.telemetryJson, t) ? t : mj::Value::MakeObject();
        arr.push(o);
    }
    return arr.dump();
}

// GET console_open?device_id=...; lastId = newest stored line id.
bool ManagerClient::ConsoleOpen(const std::string& id, long long& lastId, std::string& err)
{
    mj::Value v;
    if (!Call("GET", "console_open", "device_id=" + iot::http::UrlEncode(id), std::string(), std::string(), 10000, v, err)) return false;
    lastId = v["last_id"].asInt();
    return true;
}

// GET console_read?device_id=...&after=...; returns new lines and the device's online flag.
bool ManagerClient::ConsoleRead(const std::string& id, long long after, std::vector<ConsoleLine>& lines, bool& online, std::string& err)
{
    mj::Value v;
    std::string q = "device_id=" + iot::http::UrlEncode(id) + "&after=" + std::to_string(after);
    if (!Call("GET", "console_read", q, std::string(), std::string(), 10000, v, err)) return false;
    lines.clear();
    for (const auto& l : v["lines"].items()) lines.push_back({ l["id"].asInt(), l["text"].asString() });
    online = v["online"].asBool();
    return true;
}

// POSTs {device_id, command} to console_send.
bool ManagerClient::ConsoleSend(const std::string& id, const std::string& command, std::string& err)
{
    mj::Value body = mj::Value::MakeObject();
    body["device_id"] = id;
    body["command"] = command;
    mj::Value v;
    return Call("POST", "console_send", std::string(), body.dump(), "application/json", 10000, v, err);
}

// POSTs {device_id, tag} to set_tag.
bool ManagerClient::SetTag(const std::string& id, const std::string& tag, std::string& err)
{
	mj::Value body = mj::Value::MakeObject();
	body["device_id"] = id;
	body["tag"] = tag;
	mj::Value v;
	return Call("POST", "set_tag", std::string(), body.dump(), "application/json", 10000, v, err);
}

// POSTs {device_id} to delete_device.
bool ManagerClient::DeleteDevice(const std::string& id, std::string& err)
{
	mj::Value body = mj::Value::MakeObject();
	body["device_id"] = id;
	mj::Value v;
	return Call("POST", "delete_device", std::string(), body.dump(), "application/json", 10000, v, err);
}
