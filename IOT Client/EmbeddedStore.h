// EmbeddedStore.h : the simulated device's "flash memory" - all device data lives inside its own
// executable (a data block appended to the program), so the client leaves no data files on disk.
//
// File layout:  [program bytes][payload][footer]
//   payload = u32 json length | JSON {"state":{...}, "blobs":[{"name":..,"size":..}]} | blob bytes...
//   footer  = "IOTFLSH1" | u64 payload length | u32 CRC32(payload) | u32 reserved      (24 bytes)
//
// How the executable is rewritten depends on the platform:
//   Windows      the running image cannot be overwritten but can be renamed: the new file is written
//                next to it, the running image is renamed to "<exe>.old~<pid>" and the new file takes its
//                place; the renamed image is deleted after the process exits (reaper / next start).
//   Linux/macOS  the new file is written next to the executable and atomically renamed over it;
//                the running process keeps the old inode.
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "../Common/MiniJson.h"

class EmbeddedStore {
public:
	EmbeddedStore();
	~EmbeddedStore();

	static std::string ExecutablePath();
	static const char* MethodDescription();

	// Reads the program and the embedded data of the running executable.
	bool Load(std::string& err);
	// Rewrites the executable with the current state and blobs.
	bool Save(std::string& err);
	// Installs a new program (executable firmware) and keeps the current data.
	bool ReplaceProgram(const std::string& program, std::string& err);
	// Factory reset: rewrites the executable without data.
	bool Erase(std::string& err);
	// Re-reads the executable file and checks a blob's CRC (A/B self-test).
	bool VerifyBlob(const std::string& name, uint32_t crc, std::string& err) const;

	// Exclusive lock so only one process runs this device at a time.
	bool AcquireInstanceLock(std::string& err);
	void ReleaseInstanceLock();

	// Writes a copy of the program without data (a brand-new device) to 'path'.
	static bool Clone(const std::string& path, std::string& err);

	// Deletes images left by previous runs (Windows) and starts the reaper for this run's old image.
	static void CleanupLeftovers();
	void SpawnReaperIfNeeded();
	// "--reap <pid> <file>": waits for <pid> to exit, then deletes <file> (Windows helper mode).
	static int RunReaper(const std::string& pid, const std::string& file);

	// Starts the (new) executable again with the same arguments.
	//   Windows: launches a new process in the same console; the caller then exits.
	//   POSIX:   execv() replaces the current process image (same PID); returns only on failure.
	bool Restart(const std::vector<std::string>& args, std::string& err);

	size_t DataSize() const { return dataSize_; }
	size_t ProgramSize() const { return program_.size(); }

	mj::Value state = mj::Value::MakeObject();
	std::map<std::string, std::string> blobs;

private:
	bool WriteImage(const std::string& image, std::string& err);
	std::string BuildPayload() const;

	std::string path_;
	std::string program_;
	size_t dataSize_ = 0;
	bool renamedRunningImage_ = false;
	std::string oldImage_;
#ifdef _WIN32
	void* mutex_ = nullptr;
#else
	int lockFd_ = -1;
#endif
};

// Splits an executable file into program and payload; false if it has no embedded data.
bool SplitEmbedded(const std::string& file, std::string& program, std::string& payload);
