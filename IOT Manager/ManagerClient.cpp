// ManagerClient.cpp : see ManagerClient.h
#include "pch.h"
#include "ManagerClient.h"

#include "../Common/IotHttp.h"

void ManagerClient::Configure(const std::vector<std::string>& servers, const std::string& key, bool insecureTls)
{
	m_key = key;
	m_insecure = insecureTls;
	iot::discovery::ScanOptions scan;
	scan.insecureTls = insecureTls;
	m_locator.SetScanOptions(scan);
	m_locator.SetConfigured(servers);
	Disconnect();
}

bool ManagerClient::Discover(std::string& err)
{
	Disconnect();
	iot::discovery::PingInfo info;
	if (!m_locator.Locate(info, m_lastFailed)) {
		err = "searching for a broadcast server (none found yet on configured/known servers or the local network)";
		return false;
	}
	m_server = info.url;
	m_serverName = info.server;
	m_lastFailed.clear();
	return true;
}

bool ManagerClient::EnsureConnected(std::string& err)
{
	return IsConnected() || Discover(err);
}

bool ManagerClient::Call(const std::string& method, const std::string& action, const std::string& query,
						 const std::string& body, const std::string& contentType, int timeoutMs,
						 mj::Value& out, std::string& err)
{
	// Two attempts: if the current server dies, rediscover and retry on the next one.
	for (int attempt = 0; attempt < 2; ++attempt) {
		if (!EnsureConnected(err)) return false;
		iot::http::Request req;
		req.method = method;
		req.url = iot::http::BuildActionUrl(m_server, action, query);
		req.body = body;
		req.timeoutMs = timeoutMs;
		req.insecureTls = m_insecure;
		req.headers.emplace_back("X-Api-Key", m_key);
		if (!contentType.empty()) req.headers.emplace_back("Content-Type", contentType);
		iot::http::Response resp;
		if (!iot::http::Perform(req, resp) || resp.status >= 500) {
			err = resp.error.empty() ? "server error HTTP " + std::to_string(resp.status) : resp.error;
			m_lastFailed = m_server;
			Disconnect();
			continue;
		}
		if (resp.status == 401) {
			err = "manager key rejected by server '" + m_serverName +
				  "' - enter the key configured in server.php (MANAGER_KEY) and click Apply & Rescan";
			return false;
		}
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

bool ManagerClient::GetDevices(std::vector<DeviceInfo>& list, std::string& err)
{
	mj::Value v;
	if (!Call("GET", "devices", std::string(), std::string(), std::string(), 8000, v, err)) return false;
	list.clear();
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
		list.push_back(std::move(info));
	}
	return true;
}

bool ManagerClient::UploadFirmware(const std::string& name, const std::string& version, const std::string& data,
								   long long& firmwareId, std::string& err)
{
	mj::Value v;
	std::string q = "name=" + iot::http::UrlEncode(name) + "&version=" + iot::http::UrlEncode(version);
	if (!Call("POST", "upload_firmware", q, data, "application/octet-stream", 120000, v, err)) return false;
	firmwareId = v["firmware_id"].asInt();
	return firmwareId > 0;
}

static std::string IdsBody(const std::vector<std::string>& ids, mj::Value body)
{
	mj::Value arr = mj::Value::MakeArray();
	for (const auto& id : ids) arr.push(id);
	body["device_ids"] = arr;
	return body.dump();
}

bool ManagerClient::Upgrade(const std::vector<std::string>& ids, long long firmwareId, const mj::Value& params, int& queued, std::string& err)
{
	mj::Value body = mj::Value::MakeObject();
	body["firmware_id"] = firmwareId;
	if (params.isObject() && params.size() > 0) body["params"] = params;
	mj::Value v;
	if (!Call("POST", "upgrade", std::string(), IdsBody(ids, body), "application/json", 10000, v, err)) return false;
	queued = static_cast<int>(v["queued"].size());
	return true;
}

bool ManagerClient::Uninstall(const std::vector<std::string>& ids, int& queued, std::string& err)
{
	mj::Value v;
	if (!Call("POST", "uninstall", std::string(), IdsBody(ids, mj::Value::MakeObject()), "application/json", 10000, v, err))
		return false;
	queued = static_cast<int>(v["queued"].size());
	return true;
}

bool ManagerClient::UploadPlugin(const std::string& name, const std::string& version, const std::string& platform,
                                 const std::string& data, long long& pluginId, std::string& err)
{
    mj::Value v;
    std::string q = "name=" + iot::http::UrlEncode(name) + "&version=" + iot::http::UrlEncode(version) +
                    "&platform=" + iot::http::UrlEncode(platform);
    if (!Call("POST", "upload_plugin", q, data, "application/octet-stream", 120000, v, err)) return false;
    pluginId = v["plugin_id"].asInt();
    return pluginId > 0;
}

bool ManagerClient::InstallPlugin(const std::vector<std::string>& ids, long long pluginId, int& queued, std::string& err)
{
    mj::Value body = mj::Value::MakeObject();
    body["plugin_id"] = pluginId;
    mj::Value v;
    if (!Call("POST", "install_plugin", std::string(), IdsBody(ids, body), "application/json", 10000, v, err)) return false;
    queued = static_cast<int>(v["queued"].size());
    return true;
}

bool ManagerClient::RemovePlugin(const std::vector<std::string>& ids, const std::string& name, int& queued, std::string& err)
{
    mj::Value body = mj::Value::MakeObject();
    body["name"] = name;
    mj::Value v;
    if (!Call("POST", "remove_plugin", std::string(), IdsBody(ids, body), "application/json", 10000, v, err)) return false;
    queued = static_cast<int>(v["queued"].size());
    return true;
}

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
        mj::Value t;
        o["telemetry"] = mj::Value::parse(s.telemetryJson, t) ? t : mj::Value::MakeObject();
        arr.push(o);
    }
    return arr.dump();
}

bool ManagerClient::ConsoleOpen(const std::string& id, long long& lastId, std::string& err)
{
    mj::Value v;
    if (!Call("GET", "console_open", "device_id=" + iot::http::UrlEncode(id), std::string(), std::string(), 10000, v, err)) return false;
    lastId = v["last_id"].asInt();
    return true;
}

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

bool ManagerClient::ConsoleSend(const std::string& id, const std::string& command, std::string& err)
{
    mj::Value body = mj::Value::MakeObject();
    body["device_id"] = id;
    body["command"] = command;
    mj::Value v;
    return Call("POST", "console_send", std::string(), body.dump(), "application/json", 10000, v, err);
}

bool ManagerClient::SetTag(const std::string& id, const std::string& tag, std::string& err)
{
	mj::Value body = mj::Value::MakeObject();
	body["device_id"] = id;
	body["tag"] = tag;
	mj::Value v;
	return Call("POST", "set_tag", std::string(), body.dump(), "application/json", 10000, v, err);
}

bool ManagerClient::DeleteDevice(const std::string& id, std::string& err)
{
	mj::Value body = mj::Value::MakeObject();
	body["device_id"] = id;
	mj::Value v;
	return Call("POST", "delete_device", std::string(), body.dump(), "application/json", 10000, v, err);
}
