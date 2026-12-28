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
//                Full old-image name: "<exe>.old~<pid>~<tick>"; the temp file is "<exe>.new~<pid>".
//   Linux/macOS  the new file is written next to the executable and atomically renamed over it;
//                the running process keeps the old inode.
//                Temp file name: ".<exe-name>.tmp<pid>" (hidden, same directory so rename is atomic).
//
// All integers in the payload and footer are little-endian.
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "../Common/MiniJson.h"

// The device's persistent storage. Holds the program bytes of the running executable plus the
// decoded data (a JSON 'state' object and named binary 'blobs'), and knows how to write them back
// into the executable file. Also owns the per-device instance lock. Not thread-safe.
class EmbeddedStore {
public:
	// Remembers the path of the running executable (ExecutablePath()). Does not read the file -
	// call Load() for that - and does not take the instance lock.
	EmbeddedStore();
	// Releases the instance lock if this object holds it.
	~EmbeddedStore();

	// Returns the absolute UTF-8 path of the running executable, or "" if it cannot be determined.
	//   Windows: GetModuleFileNameW.  macOS: _NSGetExecutablePath + realpath.  Linux: /proc/self/exe.
	static std::string ExecutablePath();
	// Returns a static, human-readable description of how this platform rewrites the executable
	// (for status/log output). The pointer is to a string literal; never free it.
	static const char* MethodDescription();

	// Reads the program and the embedded data of the running executable.
	// Replaces 'state', 'blobs' and the cached program. A file without (valid) embedded data is a
	// brand-new device: returns true with empty state. Returns false and sets 'err' if the file
	// cannot be read or the JSON / blob section is corrupt (state may then be partially reset).
	bool Load(std::string& err);
	// Rewrites the executable with the current state and blobs.
	// Builds [program][payload][footer] and hands it to WriteImage(). On success updates
	// DataSize(); on failure returns false with 'err' set and the file is left unchanged.
	bool Save(std::string& err);
	// Installs a new program (executable firmware) and keeps the current data.
	// 'program' is the raw new executable; any data embedded in it is stripped first. Takes
	// effect on the next start (see Restart()). On failure the previous program is kept.
	bool ReplaceProgram(const std::string& program, std::string& err);
	// Factory reset: rewrites the executable without data.
	// Clears 'state' and 'blobs' in memory only if the file was rewritten successfully.
	bool Erase(std::string& err);
	// Re-reads the executable file and checks a blob's CRC (A/B self-test).
	// 'name' = blob to check, 'crc' = expected CRC32 of its contents. Uses a separate temporary
	// store, so this object's in-memory data is not touched. False + 'err' if missing/mismatched.
	bool VerifyBlob(const std::string& name, uint32_t crc, std::string& err) const;

	// Exclusive lock so only one process runs this device at a time.
	//   Windows: named mutex "Local\iot-client-<hash of lower-cased exe path>".
	//   POSIX:   non-blocking flock(LOCK_EX) on the executable file itself.
	// Returns false with a user-facing 'err' if another process already holds the lock.
	bool AcquireInstanceLock(std::string& err);
	// Drops the instance lock (no-op if not held). Called by the destructor and by Restart().
	void ReleaseInstanceLock();

	// Writes a copy of the program without data (a brand-new device) to 'path'.
	// Overwrites 'path' if it exists; on POSIX also makes it executable (0755).
	// Returns false with 'err' set if the own executable cannot be read or 'path' cannot be written.
	static bool Clone(const std::string& path, std::string& err);

	// Deletes images left by previous runs (Windows) and starts the reaper for this run's old image.
	// More precisely: removes "<exe>.old~*" / "<exe>.new~*" (Windows) or ".<exe>.tmp*" (POSIX)
	// files whose owning process is gone. On Windows, files of a still-running process are
	// deleted by a detached background thread once that process exits. Errors are ignored.
	static void CleanupLeftovers();
	// Windows: if this run renamed its running image aside, launches a hidden "--reap" copy of
	// the new executable that deletes the old image after this process exits. POSIX: no-op.
	// Call this just before exiting. Failure to start the reaper is ignored (next start cleans up).
	void SpawnReaperIfNeeded();
	// "--reap <pid> <file>": waits for <pid> to exit, then deletes <file> (Windows helper mode).
	// Waits up to 60 s for the process, then retries the delete for ~10 s. Returns the process exit
	// code: 0 = deleted (or already gone), 1 = could not delete. POSIX: does nothing, returns 0.
	static int RunReaper(const std::string& pid, const std::string& file);

	// Starts the (new) executable again with the same arguments.
	//   Windows: launches a new process in the same console; the caller then exits.
	//            ('args' is ignored - the original command line is reused.)
	//   POSIX:   execv() replaces the current process image (same PID); returns only on failure.
	// Releases the instance lock first so the new process can take it. False + 'err' on failure
	// (note: the lock is NOT re-acquired in that case).
	bool Restart(const std::vector<std::string>& args, std::string& err);

	// Bytes of embedded data (payload + footer) currently in the executable; 0 for a new device.
	size_t DataSize() const { return dataSize_; }
	// Size in bytes of the program part (the executable without embedded data).
	size_t ProgramSize() const { return program_.size(); }

	// Device settings/state as a JSON object; stored in the payload's JSON under "state".
	mj::Value state = mj::Value::MakeObject();
	// Named binary blobs (e.g. installed plugin libraries): name -> raw bytes. Stored after the
	// JSON in the payload, in map (alphabetical) order; their sizes are listed in the JSON.
	std::map<std::string, std::string> blobs;

private:
	// Atomically replaces the executable file at path_ with 'image' (platform-specific, see the
	// file header). Returns false with 'err' set if the file could not be replaced; the original
	// file is then kept. POSIX: also moves the instance lock to the new file.
	bool WriteImage(const std::string& image, std::string& err);
	// Serializes 'state' and 'blobs' into the payload format: u32 json length | JSON | blob bytes.
	std::string BuildPayload() const;

	// UTF-8 path of the executable this store reads and rewrites.
	std::string path_;
	// Program bytes (executable without embedded data); the base for every rewrite.
	std::string program_;
	// Size of the embedded data currently on disk (payload + footer), see DataSize().
	size_t dataSize_ = 0;
	// Windows: true once this process has renamed its own running image aside at least once.
	// Later rewrites can then delete the intermediate image directly (it is not running).
	bool renamedRunningImage_ = false;
	// Windows: path of the renamed running image that must be deleted after exit (by the reaper).
	std::string oldImage_;
#ifdef _WIN32
	// Windows: HANDLE of the named instance mutex (void* to keep <windows.h> out of the header).
	void* mutex_ = nullptr;
#else
	// POSIX: descriptor of the executable file holding the flock, or -1 when not locked.
	int lockFd_ = -1;
#endif
};

// Splits an executable file into program and payload; false if it has no embedded data.
// 'file' = full file contents. On return 'program' holds the bytes before the payload (the whole
// file if there is no valid data) and 'payload' the data block (empty if none). A footer with a
// bad magic, impossible length or CRC mismatch is treated as "no embedded data".
bool SplitEmbedded(const std::string& file, std::string& program, std::string& payload);
