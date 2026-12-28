// LocalDb.h : local SQLite storage for the manager (Windows built-in winsqlite3, no extra DLLs).
#pragma once

#include <string>
#include <vector>

#include "ManagerClient.h"

// Forward declaration so this header does not need the SQLite header.
struct sqlite3;

// Small wrapper around one SQLite connection holding two tables:
//   settings (key/value strings, e.g. server list, manager key) and
//   devices  (last known DeviceInfo per device, shown when no server is reachable).
// Not thread-safe: use one instance from one thread at a time.
class LocalDb {
public:
	// Closes the database if it is still open.
	~LocalDb() { Close(); }

	// Opens (creating if needed) the database file at path and creates/migrates the schema.
	// Any previously open database is closed first. Returns false with err set if the file cannot
	// be opened or the tables cannot be created (the object is then closed).
	bool Open(const std::wstring& path, std::string& err);
	// Closes the connection; safe to call when not open.
	void Close();
	// True while a database connection is open.
	bool IsOpen() const { return m_db != nullptr; }

	// Reads one setting. Returns false (value untouched) if the db is closed, the key does not
	// exist or the query fails; true with value set otherwise.
	bool GetSetting(const std::string& key, std::string& value);
	// Inserts or overwrites one setting. Returns false if the db is closed or the write fails.
	bool SetSetting(const std::string& key, const std::string& value);

	// Inserts/updates all given devices in one transaction (rows of devices not in the list are kept)
	// and stamps them with the current time in saved_at. On any error the transaction is rolled
	// back, err is set and false is returned.
	bool SaveDevices(const std::vector<DeviceInfo>& devices, std::string& err);
	// Replaces devices with all stored rows, ordered by device id. Returns false with err set if
	// the db is closed or the query cannot be prepared.
	bool LoadDevices(std::vector<DeviceInfo>& devices, std::string& err);

	// Returns %LOCALAPPDATA%\IOTManager\iotmanager.db (falls back to .\IOTManager when the variable
	// is missing) and creates the IOTManager folder if needed.
	static std::wstring DefaultPath();

private:
	// Runs one or more SQL statements without results. Returns false with SQLite's message in err.
	bool Exec(const char* sql, std::string& err);
	sqlite3* m_db = nullptr;   // open connection, nullptr when closed
};
