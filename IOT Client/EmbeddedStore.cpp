// EmbeddedStore.cpp : see EmbeddedStore.h
#include "EmbeddedStore.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <climits>
#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#endif

// Standard CRC-32 of 'data'; defined in IOT Client.cpp. Protects the payload in the footer.
uint32_t Crc32(const std::string& data);   // IOT Client.cpp

namespace fs = std::filesystem;

// File-local helpers (internal linkage).
namespace {

// Signature at the start of the footer ("IOTFLSH1", not NUL-terminated) marking embedded data.
const char kMagic[8] = { 'I', 'O', 'T', 'F', 'L', 'S', 'H', '1' };
// Footer size: 8 magic + 8 payload length + 4 CRC32 + 4 reserved bytes.
const size_t kFooter = 24;

// Appends 'v' to 's' as 4 little-endian bytes.
void PutU32(std::string& s, uint32_t v) { for (int i = 0; i < 4; ++i) s += static_cast<char>((v >> (8 * i)) & 0xFF); }
// Appends 'v' to 's' as 8 little-endian bytes.
void PutU64(std::string& s, uint64_t v) { for (int i = 0; i < 8; ++i) s += static_cast<char>((v >> (8 * i)) & 0xFF); }
// Reads an n-byte (n <= 8) little-endian unsigned integer from 's' at offset 'o'.
// No bounds checking: the caller must ensure o + n <= s.size().
uint64_t GetLE(const std::string& s, size_t o, int n) {
	uint64_t v = 0;
	// walk from the most significant (last) byte down to the first
	for (int i = n - 1; i >= 0; --i) v = (v << 8) | static_cast<unsigned char>(s[o + static_cast<size_t>(i)]);
	return v;
}

// Reads the whole file at UTF-8 'path' into 'out' (binary). Returns false if it cannot be opened.
// Works on a running executable too (opened read-only, sharing allowed).
bool ReadFile(const std::string& path, std::string& out) {
	std::ifstream in(fs::u8path(path), std::ios::binary);
	if (!in) return false;
	std::ostringstream ss;
	ss << in.rdbuf();
	out = ss.str();
	return true;
}

#ifdef _WIN32
// Windows: converts UTF-8 to UTF-16 for the wide (W) Win32 APIs. Returns "" on conversion failure.
std::wstring Widen(const std::string& s) {
	// n = required length in wchar_t including the terminating NUL
	int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
	std::wstring w(static_cast<size_t>(n > 0 ? n : 1), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
	w.resize(wcslen(w.c_str()));
	return w;
}
// Windows: converts UTF-16 to UTF-8. Returns "" on conversion failure.
std::string Narrow(const std::wstring& w) {
	// n = required length in bytes including the terminating NUL
	int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
	std::string s(static_cast<size_t>(n > 0 ? n : 1), '\0');
	WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &s[0], n, nullptr, nullptr);
	s.resize(strlen(s.c_str()));
	return s;
}
// Windows: true if a process with this PID exists and has not exited yet. Returns false if the
// process cannot be opened (gone, or no access) - callers then treat its files as stale.
bool ProcessAlive(unsigned long pid) {
	HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
	if (!h) return false;
	bool alive = WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
	CloseHandle(h);
	return alive;
}
#endif

} // namespace

// Splits an executable file into program and payload (see header).
bool SplitEmbedded(const std::string& file, std::string& program, std::string& payload) {
	// default result: everything is program, no data
	program = file;
	payload.clear();
	if (file.size() < kFooter) return false;
	// f = offset of the footer (the last 24 bytes of the file)
	size_t f = file.size() - kFooter;
	if (std::memcmp(file.data() + f, kMagic, 8) != 0) return false;
	// footer: [0..7] magic, [8..15] payload length, [16..19] CRC32 of payload, [20..23] reserved
	uint64_t len = GetLE(file, f + 8, 8);
	uint32_t crc = static_cast<uint32_t>(GetLE(file, f + 16, 4));
	// the payload sits directly before the footer, so it cannot be longer than everything before it
	if (len > f) return false;
	payload = file.substr(static_cast<size_t>(f - len), static_cast<size_t>(len));
	if (Crc32(payload) != crc) { payload.clear(); return false; }
	program = file.substr(0, static_cast<size_t>(f - len));
	return true;
}

// Binds the store to the running executable's path.
EmbeddedStore::EmbeddedStore() : path_(ExecutablePath()) {}

// Releases the instance lock.
EmbeddedStore::~EmbeddedStore() { ReleaseInstanceLock(); }

// Absolute path of the running executable (platform-specific).
std::string EmbeddedStore::ExecutablePath() {
#ifdef _WIN32
	// 32768 wide chars = maximum extended-length path, so long paths are not truncated
	std::wstring buf(32768, L'\0');
	DWORD n = GetModuleFileNameW(nullptr, &buf[0], static_cast<DWORD>(buf.size()));
	buf.resize(n);
	return Narrow(buf);
#elif defined(__APPLE__)
	char buf[PATH_MAX];
	uint32_t size = sizeof(buf);
	if (_NSGetExecutablePath(buf, &size) != 0) return std::string();
	// _NSGetExecutablePath may return a relative/symlinked path; resolve it to the real file
	char real[PATH_MAX];
	return realpath(buf, real) ? std::string(real) : std::string(buf);
#else
	char buf[PATH_MAX];
	// readlink does not NUL-terminate; reserve one byte for the terminator
	ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
	if (n <= 0) return std::string();
	buf[n] = '\0';
	return buf;
#endif
}

// Human-readable description of the rewrite method used on this platform.
const char* EmbeddedStore::MethodDescription() {
#ifdef _WIN32
	return "Windows: rename running image, write new executable, delete old image after exit";
#else
	return "POSIX: write new executable and atomically rename it over the old one";
#endif
}

// Reads program + embedded state/blobs from the executable file.
bool EmbeddedStore::Load(std::string& err) {
	// file = complete executable contents; payload = embedded data block (if any)
	std::string file, payload;
	if (path_.empty() || !ReadFile(path_, file)) {
		err = "cannot read own executable " + path_;
		return false;
	}
	// start from an empty device; filled below if data is found
	state = mj::Value::MakeObject();
	blobs.clear();
	dataSize_ = 0;
	if (!SplitEmbedded(file, program_, payload)) return true;   // no data yet: brand-new device
	dataSize_ = payload.size() + kFooter;
	if (payload.size() < 4) return true;
	// payload layout: u32 jsonLen | JSON (jsonLen bytes) | blob bytes back to back
	uint32_t jsonLen = static_cast<uint32_t>(GetLE(payload, 0, 4));
	if (4ull + jsonLen > payload.size()) { err = "embedded data is corrupt"; return false; }
	mj::Value doc;
	if (!mj::Value::parse(payload.substr(4, jsonLen), doc)) { err = "embedded data is corrupt"; return false; }
	if (doc["state"].isObject()) state = doc["state"];
	// offset = read position of the next blob; blobs follow the JSON in the order listed in "blobs"
	size_t offset = 4 + jsonLen;
	for (const auto& b : doc["blobs"].items()) {
		size_t size = static_cast<size_t>(b["size"].asInt());
		if (offset + size > payload.size()) { err = "embedded blob is truncated"; return false; }
		blobs[b["name"].asString()] = payload.substr(offset, size);
		offset += size;
	}
	return true;
}

// Serializes state + blobs into the payload format.
std::string EmbeddedStore::BuildPayload() const {
	// JSON part: the state plus a table of contents (name + size) for the blobs
	mj::Value doc = mj::Value::MakeObject();
	doc["state"] = state;
	mj::Value list = mj::Value::MakeArray();
	for (const auto& kv : blobs) {
		mj::Value b = mj::Value::MakeObject();
		b["name"] = kv.first;
		b["size"] = static_cast<long long>(kv.second.size());
		list.push(b);
	}
	doc["blobs"] = list;
	std::string json = doc.dump();
	// binary part: length prefix, JSON, then the blob bytes in the same (map) order as the table
	std::string payload;
	PutU32(payload, static_cast<uint32_t>(json.size()));
	payload += json;
	for (const auto& kv : blobs) payload += kv.second;
	return payload;
}

// Writes program + current data back into the executable.
bool EmbeddedStore::Save(std::string& err) {
	std::string payload = BuildPayload();
	// image = the complete new executable file: [program][payload][footer]
	std::string image = program_;
	image += payload;
	// 24-byte footer: magic, payload length, payload CRC32, reserved (0)
	image.append(kMagic, 8);
	PutU64(image, payload.size());
	PutU32(image, Crc32(payload));
	PutU32(image, 0);
	if (!WriteImage(image, err)) return false;
	dataSize_ = payload.size() + kFooter;
	return true;
}

// Swaps in a new program while keeping the current data.
bool EmbeddedStore::ReplaceProgram(const std::string& program, std::string& err) {
	// old = current program, restored if the save fails so memory matches the file on disk
	std::string old = program_;
	// plain = new program with any embedded data removed; payload is discarded
	std::string plain, payload;
	SplitEmbedded(program, plain, payload);           // firmware files never carry device data
	program_ = plain;
	if (Save(err)) return true;
	program_ = old;
	return false;
}

// Factory reset: program only, no data.
bool EmbeddedStore::Erase(std::string& err) {
	if (!WriteImage(program_, err)) return false;
	state = mj::Value::MakeObject();
	blobs.clear();
	dataSize_ = 0;
	return true;
}

// Re-reads the file from disk and checks one blob's CRC.
bool EmbeddedStore::VerifyBlob(const std::string& name, uint32_t crc, std::string& err) const {
	// independent store so the check reads what is really on disk, not our in-memory copy
	EmbeddedStore check;
	check.path_ = path_;
	if (!check.Load(err)) return false;
	auto it = check.blobs.find(name);
	if (it == check.blobs.end()) { err = "blob " + name + " missing after write"; return false; }
	if (Crc32(it->second) != crc) { err = "blob " + name + " CRC mismatch after write"; return false; }
	return true;
}

// Writes a data-free copy of the program to 'path'.
bool EmbeddedStore::Clone(const std::string& path, std::string& err) {
	std::string file, program, payload;
	if (!ReadFile(ExecutablePath(), file)) { err = "cannot read own executable"; return false; }
	// strip the device data; 'program' is the whole file if there is none
	SplitEmbedded(file, program, payload);
	std::ofstream out(fs::u8path(path), std::ios::binary | std::ios::trunc);
	out.write(program.data(), static_cast<std::streamsize>(program.size()));
	if (!out) { err = "cannot write " + path; return false; }
	out.close();
#ifndef _WIN32
	// a freshly created file is not executable on POSIX; make the clone runnable
	chmod(path.c_str(), 0755);
#endif
	return true;
}

// ---------------------------------------------------------------------------------------------
// Windows implementation
// ---------------------------------------------------------------------------------------------
#ifdef _WIN32

// Windows: write "<exe>.new~<pid>", then swap it in (renaming the running image aside if needed).
bool EmbeddedStore::WriteImage(const std::string& image, std::string& err) {
	std::wstring exe = Widen(path_);
	// tmp = new image written next to the exe (same volume, so MoveFileEx is a cheap rename)
	std::wstring tmp = exe + L".new~" + std::to_wstring(GetCurrentProcessId());
	HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE) { err = "cannot create " + Narrow(tmp); return false; }
	DWORD written = 0;
	BOOL ok = WriteFile(h, image.data(), static_cast<DWORD>(image.size()), &written, nullptr) && written == image.size();
	// make sure the data is on disk before the file becomes the executable
	FlushFileBuffers(h);
	CloseHandle(h);
	if (!ok) { DeleteFileW(tmp.c_str()); err = "write failed"; return false; }

	// simple case: the exe is not in use (e.g. it was already renamed aside earlier in this run)
	if (MoveFileExW(tmp.c_str(), exe.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
	DWORD e = GetLastError();
	if (e == ERROR_ACCESS_DENIED || e == ERROR_SHARING_VIOLATION) {
		// the executable is a running image: move it aside, put the new file in its place
		// (Windows locks a running image against writes/deletes, but still allows renaming it)
		// old = unique aside-name "<exe>.old~<pid>~<tick>"; the pid lets CleanupLeftovers spot dead owners
		std::wstring old = exe + L".old~" + std::to_wstring(GetCurrentProcessId()) + L"~" + std::to_wstring(GetTickCount64());
		if (MoveFileExW(exe.c_str(), old.c_str(), 0)) {
			if (MoveFileExW(tmp.c_str(), exe.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
				// hide the aside image so it does not clutter the folder until it is deleted
				SetFileAttributesW(old.c_str(), FILE_ATTRIBUTE_HIDDEN);
				if (renamedRunningImage_) {
					DeleteFileW(Widen(oldImage_).c_str());     // a previous replacement (not running) - remove now
				}
				// first rename: 'old' is the running image and must wait for the reaper; on later renames
				// try to delete it now and only remember it if that fails
				if (!renamedRunningImage_ || !DeleteFileW(old.c_str())) oldImage_ = Narrow(old);
				renamedRunningImage_ = true;
				return true;
			}
			MoveFileExW(old.c_str(), exe.c_str(), 0);          // roll back
		}
	}
	DeleteFileW(tmp.c_str());
	err = "cannot replace executable (error " + std::to_string(GetLastError()) + ")";
	return false;
}

// Windows: instance lock via a named mutex derived from the exe path.
bool EmbeddedStore::AcquireInstanceLock(std::string& err) {
	// paths are case-insensitive on Windows, so lower-case before hashing
	std::wstring name = Widen(path_);
	for (auto& c : name) c = static_cast<wchar_t>(towlower(c));
	// hash keeps the mutex name short and free of '\' (not allowed in object names)
	size_t h = std::hash<std::wstring>{}(name);
	// "Local\" = per-session namespace; no special privileges needed
	std::wstring mutexName = L"Local\\iot-client-" + std::to_wstring(h);
	HANDLE m = CreateMutexW(nullptr, FALSE, mutexName.c_str());
	if (!m) { err = "cannot create instance lock"; return false; }
	// the mutex is only used as an "exists" flag: if another process created it, the device is busy
	if (GetLastError() == ERROR_ALREADY_EXISTS) {
		CloseHandle(m);
		err = "this device (" + path_ + ") is already running - copy the executable (or use --clone) to simulate another device";
		return false;
	}
	mutex_ = m;
	return true;
}

// Windows: closes the mutex handle (the name disappears when the last handle closes).
void EmbeddedStore::ReleaseInstanceLock() {
	if (mutex_) { CloseHandle(static_cast<HANDLE>(mutex_)); mutex_ = nullptr; }
}

// Windows: deletes stale "<exe>.old~*" / "<exe>.new~*" files; waits in background for live owners.
void EmbeddedStore::CleanupLeftovers() {
	fs::path exe = fs::u8path(ExecutablePath());
	// ec swallows filesystem errors: cleanup is best-effort
	std::error_code ec;
	// files whose owning process is still running: (owner pid, file path)
	std::vector<std::pair<unsigned long, fs::path>> waiting;
	for (const auto& entry : fs::directory_iterator(exe.parent_path(), ec)) {
		std::wstring name = entry.path().filename().wstring();
		std::wstring prefixOld = exe.filename().wstring() + L".old~";
		std::wstring prefixNew = exe.filename().wstring() + L".new~";
		bool isOld = name.rfind(prefixOld, 0) == 0, isNew = name.rfind(prefixNew, 0) == 0;
		if (!isOld && !isNew) continue;
		// both prefixes have the same length, so the owner pid always starts right after the prefix
		unsigned long pid = std::wcstoul(name.c_str() + prefixOld.size(), nullptr, 10);
		if (pid == GetCurrentProcessId()) continue;
		if (ProcessAlive(pid)) waiting.emplace_back(pid, entry.path());
		else fs::remove(entry.path(), ec);
	}
	if (waiting.empty()) return;
	// e.g. the previous process is still exiting after an executable swap
	// detached thread: wait up to 30 s per owner, then retry the delete for ~5 s (20 x 250 ms)
	std::thread([waiting] {
		for (const auto& w : waiting) {
			HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, w.first);
			if (h) { WaitForSingleObject(h, 30000); CloseHandle(h); }
			for (int i = 0; i < 20 && fs::exists(w.second); ++i) {
				std::error_code e2;
				// clear hidden/read-only attributes, which can block deletion
				SetFileAttributesW(w.second.c_str(), FILE_ATTRIBUTE_NORMAL);
				if (fs::remove(w.second, e2)) break;
				std::this_thread::sleep_for(std::chrono::milliseconds(250));
			}
		}
	}).detach();
}

// Windows: starts a hidden "--reap <pid> <oldImage>" helper that deletes our old image after exit.
void EmbeddedStore::SpawnReaperIfNeeded() {
	if (oldImage_.empty()) return;
	// the reaper is the NEW executable (path_), so it does not keep the old image locked itself
	std::wstring exe = Widen(path_);
	// cmd = full command line; CreateProcessW needs a writable buffer, hence &cmd[0] below
	std::wstring cmd = L"\"" + exe + L"\" --reap " + std::to_wstring(GetCurrentProcessId()) + L" \"" + Widen(oldImage_) + L"\"";
	STARTUPINFOW si{};
	si.cb = sizeof(si);
	PROCESS_INFORMATION pi{};
	if (CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW | DETACHED_PROCESS, nullptr, nullptr, &si, &pi)) {
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
	}
}

// Windows: launches the (new) exe with the original command line in the same console.
bool EmbeddedStore::Restart(const std::vector<std::string>& args, std::string& err) {
	(void)args;
	ReleaseInstanceLock();                       // the new process takes the device over
	std::wstring exe = Widen(path_);
	// reuse the exact original command line (copied, because CreateProcessW may modify it)
	std::wstring cmd = GetCommandLineW();
	STARTUPINFOW si{};
	si.cb = sizeof(si);
	PROCESS_INFORMATION pi{};
	if (!CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
		err = "cannot start new executable (error " + std::to_string(GetLastError()) + ")";
		return false;
	}
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	return true;
}

// Windows: "--reap" helper mode - wait for 'pid' to exit, then delete 'file'.
int EmbeddedStore::RunReaper(const std::string& pid, const std::string& file) {
	// wait (max 60 s) for the old process; if it is already gone OpenProcess fails and we go on
	HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, std::stoul(pid));
	if (h) { WaitForSingleObject(h, 60000); CloseHandle(h); }
	std::wstring path = Widen(file);
	// retry for ~10 s: the image may stay locked briefly after the process has exited
	for (int i = 0; i < 40; ++i) {
		SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
		if (DeleteFileW(path.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND) return 0;
		Sleep(250);
	}
	return 1;
}

// ---------------------------------------------------------------------------------------------
// POSIX (Linux / macOS) implementation
// ---------------------------------------------------------------------------------------------
#else  // POSIX

// POSIX: write ".<exe>.tmp<pid>", fsync, then rename() it atomically over the executable.
bool EmbeddedStore::WriteImage(const std::string& image, std::string& err) {
	fs::path exe(path_);
	// tmp = hidden temp file in the same directory (rename is only atomic within one filesystem)
	std::string tmp = (exe.parent_path() / ("." + exe.filename().string() + ".tmp" + std::to_string(getpid()))).string();
	struct stat st{};
	// mode = permission bits to give the new file: copied from the current exe, else rwxr-xr-x
	mode_t mode = stat(path_.c_str(), &st) == 0 ? (st.st_mode & 07777) : 0755;
	// fd = temp file descriptor; O_CLOEXEC so it does not leak into an execv'd process
	int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
	if (fd < 0) { err = "cannot create " + tmp; return false; }
	// done = bytes written so far; write() may write less than requested, so loop
	size_t done = 0;
	while (done < image.size()) {
		ssize_t n = write(fd, image.data() + done, image.size() - done);
		if (n <= 0) break;
		done += static_cast<size_t>(n);
	}
	// fsync before rename: otherwise a crash could leave the rename on disk but not the data,
	// i.e. an empty/truncated executable - the device would be bricked
	bool ok = done == image.size() && fsync(fd) == 0;
	// open() applies the umask; set the exact mode explicitly
	fchmod(fd, mode);
	close(fd);
	if (!ok || rename(tmp.c_str(), path_.c_str()) != 0) {
		unlink(tmp.c_str());
		err = "cannot replace executable";
		return false;
	}
	// keep holding the instance lock on the new file
	// flock is bound to the inode: after the rename our lock is on the old (now unlinked) inode,
	// so a second process could lock the new file. Re-take the lock on the new file.
	if (lockFd_ >= 0) {
		// fd2 = descriptor of the new executable that will carry the lock from now on
		int fd2 = open(path_.c_str(), O_RDONLY | O_CLOEXEC);
		if (fd2 >= 0 && flock(fd2, LOCK_EX | LOCK_NB) == 0) { close(lockFd_); lockFd_ = fd2; }
		else if (fd2 >= 0) close(fd2);
	}
	return true;
}

// POSIX: instance lock via non-blocking exclusive flock on the executable.
bool EmbeddedStore::AcquireInstanceLock(std::string& err) {
	// fd = executable opened read-only just to hold the lock; kept open in lockFd_
	int fd = open(path_.c_str(), O_RDONLY | O_CLOEXEC);
	if (fd < 0) { err = "cannot open own executable"; return false; }
	if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
		close(fd);
		err = "this device (" + path_ + ") is already running - copy the executable (or use --clone) to simulate another device";
		return false;
	}
	lockFd_ = fd;
	return true;
}

// POSIX: closing the descriptor releases the flock.
void EmbeddedStore::ReleaseInstanceLock() {
	if (lockFd_ >= 0) { close(lockFd_); lockFd_ = -1; }
}

// POSIX: deletes ".<exe>.tmp<pid>" files left by crashed processes.
void EmbeddedStore::CleanupLeftovers() {
	fs::path exe(ExecutablePath());
	// ec swallows filesystem errors: cleanup is best-effort
	std::error_code ec;
	// prefix of temp files written by WriteImage; the owner pid follows it
	std::string prefix = "." + exe.filename().string() + ".tmp";
	for (const auto& entry : fs::directory_iterator(exe.parent_path(), ec)) {
		std::string name = entry.path().filename().string();
		if (name.rfind(prefix, 0) != 0) continue;
		pid_t pid = static_cast<pid_t>(std::atoi(name.c_str() + prefix.size()));
		// kill(pid, 0) sends no signal, it only checks whether the process exists
		if (pid > 0 && pid != getpid() && kill(pid, 0) != 0) fs::remove(entry.path(), ec);
	}
}

// POSIX: nothing to reap - rename() never leaves an old image behind.
void EmbeddedStore::SpawnReaperIfNeeded() {}

// POSIX: reaper mode is not used; always succeeds.
int EmbeddedStore::RunReaper(const std::string&, const std::string&) { return 0; }

// POSIX: execv() the (new) executable in place; returns only on failure.
bool EmbeddedStore::Restart(const std::vector<std::string>& args, std::string& err) {
    // release first: the lock fd is O_CLOEXEC and the new image re-acquires it itself
    ReleaseInstanceLock();
    // argv = NULL-terminated C array pointing into 'args' (which outlives the execv call)
    std::vector<char*> argv;
    for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    // execv discards unflushed stdio buffers, so flush pending output first
    std::fflush(stdout);
    execv(path_.c_str(), argv.data());          // only returns on failure
    err = std::string("execv failed: ") + std::strerror(errno);
    return false;
}

#endif
