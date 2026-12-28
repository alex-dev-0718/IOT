// LocalDb.cpp : see LocalDb.h
#include "pch.h"
#include "LocalDb.h"

#include <ctime>
#include <winsqlite/winsqlite3.h>

#pragma comment(lib, "winsqlite3.lib")

namespace {

std::string ToUtf8(const std::wstring& w)
{
	if (w.empty()) return std::string();
	int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
	std::string s(static_cast<size_t>(n), '\0');
	WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &s[0], n, nullptr, nullptr);
	return s;
}

std::string ColText(sqlite3_stmt* st, int col)
{
	const unsigned char* t = sqlite3_column_text(st, col);
	return t ? reinterpret_cast<const char*>(t) : std::string();
}

void BindText(sqlite3_stmt* st, int idx, const std::string& s)
{
	sqlite3_bind_text(st, idx, s.c_str(), static_cast<int>(s.size()), SQLITE_TRANSIENT);
}

struct Stmt {
	sqlite3_stmt* p = nullptr;
	~Stmt() { if (p) sqlite3_finalize(p); }
};

} // namespace

std::wstring LocalDb::DefaultPath()
{
	wchar_t buf[MAX_PATH] = { 0 };
	DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
	std::wstring dir = (n > 0 && n < MAX_PATH) ? std::wstring(buf) : std::wstring(L".");
	dir += L"\\IOTManager";
	CreateDirectoryW(dir.c_str(), nullptr);
	return dir + L"\\iotmanager.db";
}

bool LocalDb::Open(const std::wstring& path, std::string& err)
{
	Close();
	if (sqlite3_open_v2(ToUtf8(path).c_str(), &m_db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK) {
		err = m_db ? sqlite3_errmsg(m_db) : "cannot open database";
		Close();
		return false;
	}
	sqlite3_busy_timeout(m_db, 3000);
	bool ok = Exec("CREATE TABLE IF NOT EXISTS settings (key TEXT PRIMARY KEY, value TEXT NOT NULL);"
				"CREATE TABLE IF NOT EXISTS devices ("
				" device_id TEXT PRIMARY KEY, online INTEGER, ip TEXT, local_ip TEXT, tag TEXT, platform TEXT,"
				" firmware TEXT, fw_status TEXT, fw_progress INTEGER, fw_message TEXT, voltage REAL, current REAL,"
				" state TEXT, last_seen INTEGER, last_server TEXT, saved_at INTEGER);", err);
	if (ok) {
		// databases created by older versions have no plugins column; the error is expected once it exists
		std::string ignore;
		Exec("ALTER TABLE devices ADD COLUMN plugins TEXT", ignore);
		Exec("ALTER TABLE devices ADD COLUMN params TEXT", ignore);
		Exec("ALTER TABLE devices ADD COLUMN alarms TEXT", ignore);
	}
	return ok;
}

void LocalDb::Close()
{
	if (m_db) {
		sqlite3_close(m_db);
		m_db = nullptr;
	}
}

bool LocalDb::Exec(const char* sql, std::string& err)
{
	char* msg = nullptr;
	if (sqlite3_exec(m_db, sql, nullptr, nullptr, &msg) != SQLITE_OK) {
		err = msg ? msg : "sqlite error";
		sqlite3_free(msg);
		return false;
	}
	return true;
}

bool LocalDb::GetSetting(const std::string& key, std::string& value)
{
	if (!m_db) return false;
	Stmt st;
	if (sqlite3_prepare_v2(m_db, "SELECT value FROM settings WHERE key=?", -1, &st.p, nullptr) != SQLITE_OK) return false;
	BindText(st.p, 1, key);
	if (sqlite3_step(st.p) != SQLITE_ROW) return false;
	value = ColText(st.p, 0);
	return true;
}

bool LocalDb::SetSetting(const std::string& key, const std::string& value)
{
	if (!m_db) return false;
	Stmt st;
	if (sqlite3_prepare_v2(m_db, "INSERT OR REPLACE INTO settings (key, value) VALUES (?, ?)", -1, &st.p, nullptr) != SQLITE_OK)
		return false;
	BindText(st.p, 1, key);
	BindText(st.p, 2, value);
	return sqlite3_step(st.p) == SQLITE_DONE;
}

bool LocalDb::SaveDevices(const std::vector<DeviceInfo>& devices, std::string& err)
{
	if (!m_db) { err = "local database not open"; return false; }
	if (!Exec("BEGIN", err)) return false;
	Stmt st;
	const char* sql =
		"INSERT OR REPLACE INTO devices (device_id, online, ip, local_ip, tag, platform, firmware, fw_status,"
		" fw_progress, fw_message, voltage, current, state, last_seen, last_server, saved_at, plugins, params, alarms)"
		" VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)";
	if (sqlite3_prepare_v2(m_db, sql, -1, &st.p, nullptr) != SQLITE_OK) {
		err = sqlite3_errmsg(m_db);
		std::string ignore;
		Exec("ROLLBACK", ignore);
		return false;
	}
	const long long now = static_cast<long long>(std::time(nullptr));
	for (const auto& d : devices) {
		sqlite3_reset(st.p);
		BindText(st.p, 1, d.deviceId);
		sqlite3_bind_int(st.p, 2, d.online ? 1 : 0);
		BindText(st.p, 3, d.ip);
		BindText(st.p, 4, d.localIp);
		BindText(st.p, 5, d.tag);
		BindText(st.p, 6, d.platform);
		BindText(st.p, 7, d.firmware);
		BindText(st.p, 8, d.fwStatus);
		sqlite3_bind_int(st.p, 9, d.fwProgress);
		BindText(st.p, 10, d.fwMessage);
		sqlite3_bind_double(st.p, 11, d.voltage);
		sqlite3_bind_double(st.p, 12, d.current);
		BindText(st.p, 13, d.state);
		sqlite3_bind_int64(st.p, 14, d.lastSeen);
		BindText(st.p, 15, d.lastServer);
		sqlite3_bind_int64(st.p, 16, now);
		BindText(st.p, 17, PluginState::ToJson(d.plugins));
		BindText(st.p, 18, d.paramsJson);
		mj::Value alarms = mj::Value::MakeArray();
		for (const auto& a : d.alarms) alarms.push(a);
		BindText(st.p, 19, alarms.dump());
		if (sqlite3_step(st.p) != SQLITE_DONE) {
			err = sqlite3_errmsg(m_db);
			std::string ignore;
			Exec("ROLLBACK", ignore);
			return false;
		}
	}
	return Exec("COMMIT", err);
}

bool LocalDb::LoadDevices(std::vector<DeviceInfo>& devices, std::string& err)
{
	if (!m_db) { err = "local database not open"; return false; }
	Stmt st;
	const char* sql =
		"SELECT device_id, online, ip, local_ip, tag, platform, firmware, fw_status, fw_progress, fw_message,"
		" voltage, current, state, last_seen, last_server, plugins, params, alarms FROM devices ORDER BY device_id";
	if (sqlite3_prepare_v2(m_db, sql, -1, &st.p, nullptr) != SQLITE_OK) {
		err = sqlite3_errmsg(m_db);
		return false;
	}
	devices.clear();
	while (sqlite3_step(st.p) == SQLITE_ROW) {
		DeviceInfo d;
		d.deviceId = ColText(st.p, 0);
		d.online = sqlite3_column_int(st.p, 1) != 0;
		d.ip = ColText(st.p, 2);
		d.localIp = ColText(st.p, 3);
		d.tag = ColText(st.p, 4);
		d.platform = ColText(st.p, 5);
		d.firmware = ColText(st.p, 6);
		d.fwStatus = ColText(st.p, 7);
		d.fwProgress = sqlite3_column_int(st.p, 8);
		d.fwMessage = ColText(st.p, 9);
		d.voltage = sqlite3_column_double(st.p, 10);
		d.current = sqlite3_column_double(st.p, 11);
		d.state = ColText(st.p, 12);
		d.lastSeen = sqlite3_column_int64(st.p, 13);
		d.lastServer = ColText(st.p, 14);
		mj::Value plugins;
		if (mj::Value::parse(ColText(st.p, 15), plugins)) d.plugins = PluginState::FromJson(plugins);
		mj::Value params, alarms;
		if (mj::Value::parse(ColText(st.p, 16), params) && params.isObject()) d.paramsJson = params.dump();
		if (mj::Value::parse(ColText(st.p, 17), alarms))
			for (const auto& a : alarms.items()) d.alarms.push_back(a.asString());
		devices.push_back(std::move(d));
	}
	return true;
}
