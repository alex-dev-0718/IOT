// LocalDb.cpp : see LocalDb.h
#include "pch.h"
#include "LocalDb.h"

#include <ctime>
#include <winsqlite/winsqlite3.h>

// winsqlite3 ships with Windows 10+, so linking its import library is all that is needed.
#pragma comment(lib, "winsqlite3.lib")

namespace {

// Converts a UTF-16 string (e.g. a file path) to UTF-8, which is what SQLite expects.
std::string ToUtf8(const std::wstring& w)
{
	if (w.empty()) return std::string();
	// first call only measures the required buffer size in bytes
	int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
	std::string s(static_cast<size_t>(n), '\0');
	WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &s[0], n, nullptr, nullptr);
	return s;
}

// Returns column col (0-based) of the current result row as text; NULL becomes an empty string.
std::string ColText(sqlite3_stmt* st, int col)
{
	const unsigned char* t = sqlite3_column_text(st, col);
	return t ? reinterpret_cast<const char*>(t) : std::string();
}

// Binds s to parameter idx (1-based). SQLITE_TRANSIENT makes SQLite copy the text, so s may
// be a temporary.
void BindText(sqlite3_stmt* st, int idx, const std::string& s)
{
	sqlite3_bind_text(st, idx, s.c_str(), static_cast<int>(s.size()), SQLITE_TRANSIENT);
}

// RAII holder for a prepared statement: finalizes it on every return path.
struct Stmt {
	sqlite3_stmt* p = nullptr;   // filled by sqlite3_prepare_v2
	// Finalizes the statement if one was prepared.
	~Stmt() { if (p) sqlite3_finalize(p); }
};

} // namespace

// Builds the default database path under %LOCALAPPDATA% and creates its folder.
std::wstring LocalDb::DefaultPath()
{
	wchar_t buf[MAX_PATH] = { 0 };
	DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);   // 0 = missing, >= MAX_PATH = too long
	std::wstring dir = (n > 0 && n < MAX_PATH) ? std::wstring(buf) : std::wstring(L".");
	dir += L"\\IOTManager";
	CreateDirectoryW(dir.c_str(), nullptr);   // fails harmlessly if the folder already exists
	return dir + L"\\iotmanager.db";
}

// Opens/creates the database and makes sure the schema is current.
bool LocalDb::Open(const std::wstring& path, std::string& err)
{
	Close();
	// sqlite3_open_v2 may return a handle even on failure (to carry the error message), so Close() it.
	if (sqlite3_open_v2(ToUtf8(path).c_str(), &m_db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK) {
		err = m_db ? sqlite3_errmsg(m_db) : "cannot open database";
		Close();
		return false;
	}
	sqlite3_busy_timeout(m_db, 3000);   // wait up to 3 s if another process holds a lock
	// Base schema; newer columns are added below so old databases get them too.
	bool ok = Exec("CREATE TABLE IF NOT EXISTS settings (key TEXT PRIMARY KEY, value TEXT NOT NULL);"
				"CREATE TABLE IF NOT EXISTS devices ("
				" device_id TEXT PRIMARY KEY, online INTEGER, ip TEXT, local_ip TEXT, tag TEXT, platform TEXT,"
				" firmware TEXT, fw_status TEXT, fw_progress INTEGER, fw_message TEXT, voltage REAL, current REAL,"
				" state TEXT, last_seen INTEGER, last_server TEXT, saved_at INTEGER);", err);
	if (ok) {
		// Schema migrations: databases created by older versions lack the plugins/params/alarms columns.
		// ALTER TABLE fails with "duplicate column" once a column exists; that error is expected and ignored.
		std::string ignore;   // receives the expected errors, never inspected
		Exec("ALTER TABLE devices ADD COLUMN plugins TEXT", ignore);
		Exec("ALTER TABLE devices ADD COLUMN params TEXT", ignore);
		Exec("ALTER TABLE devices ADD COLUMN alarms TEXT", ignore);
	}
	return ok;
}

// Closes the connection if open.
void LocalDb::Close()
{
	if (m_db) {
		sqlite3_close(m_db);
		m_db = nullptr;
	}
}

// Runs SQL without a result set; SQLite's error text goes to err.
bool LocalDb::Exec(const char* sql, std::string& err)
{
	char* msg = nullptr;   // error message allocated by SQLite, must be freed with sqlite3_free
	if (sqlite3_exec(m_db, sql, nullptr, nullptr, &msg) != SQLITE_OK) {
		err = msg ? msg : "sqlite error";
		sqlite3_free(msg);
		return false;
	}
	return true;
}

// Looks up one setting by key.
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

// Upserts one setting.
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

// Writes all devices in a single transaction; rolls back on the first error.
bool LocalDb::SaveDevices(const std::vector<DeviceInfo>& devices, std::string& err)
{
	if (!m_db) { err = "local database not open"; return false; }
	// One transaction for all rows: much faster than one implicit transaction per INSERT, and
	// the table is never left half-updated.
	if (!Exec("BEGIN", err)) return false;
	Stmt st;
	// One prepared statement reused for every device (parameters 1..19 in column order).
	const char* sql =
		"INSERT OR REPLACE INTO devices (device_id, online, ip, local_ip, tag, platform, firmware, fw_status,"
		" fw_progress, fw_message, voltage, current, state, last_seen, last_server, saved_at, plugins, params, alarms)"
		" VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)";
	if (sqlite3_prepare_v2(m_db, sql, -1, &st.p, nullptr) != SQLITE_OK) {
		// ROLLBACK path: end the open transaction; err must keep the prepare error, so the
		// rollback's own (unlikely) error goes to a throw-away string.
		err = sqlite3_errmsg(m_db);
		std::string ignore;
		Exec("ROLLBACK", ignore);
		return false;
	}
	const long long now = static_cast<long long>(std::time(nullptr));   // saved_at stamp (Unix seconds), same for all rows
	for (const auto& d : devices) {
		sqlite3_reset(st.p);   // make the statement reusable; bindings are overwritten below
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
		// list-valued fields are stored as JSON text columns
		BindText(st.p, 17, PluginState::ToJson(d.plugins));
		BindText(st.p, 18, d.paramsJson);
		mj::Value alarms = mj::Value::MakeArray();   // alarm codes as a JSON array of strings
		for (const auto& a : d.alarms) alarms.push(a);
		BindText(st.p, 19, alarms.dump());
		if (sqlite3_step(st.p) != SQLITE_DONE) {
			// ROLLBACK path: discard the rows written so far so the table stays as it was.
			err = sqlite3_errmsg(m_db);
			std::string ignore;
			Exec("ROLLBACK", ignore);
			return false;
		}
	}
	// Commit all rows; on failure (e.g. database busy) err is set and false returned.
	return Exec("COMMIT", err);
}

// Reads every stored device row into DeviceInfo objects.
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
	// Stops at the end of the rows or on a step error (rows read so far are kept, still returns true).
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
		// JSON columns are NULL in rows written before the migration; parse failures leave defaults.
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
