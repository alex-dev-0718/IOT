// LocalDb.h : local SQLite storage for the manager (Windows built-in winsqlite3, no extra DLLs).
#pragma once

#include <string>
#include <vector>

#include "ManagerClient.h"

struct sqlite3;

class LocalDb {
public:
	~LocalDb() { Close(); }

	bool Open(const std::wstring& path, std::string& err);
	void Close();
	bool IsOpen() const { return m_db != nullptr; }

	bool GetSetting(const std::string& key, std::string& value);
	bool SetSetting(const std::string& key, const std::string& value);

	bool SaveDevices(const std::vector<DeviceInfo>& devices, std::string& err);
	bool LoadDevices(std::vector<DeviceInfo>& devices, std::string& err);

	static std::wstring DefaultPath();

private:
	bool Exec(const char* sql, std::string& err);
	sqlite3* m_db = nullptr;
};
