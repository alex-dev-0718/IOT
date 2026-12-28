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

uint32_t Crc32(const std::string& data);   // IOT Client.cpp

namespace fs = std::filesystem;

namespace {

const char kMagic[8] = { 'I', 'O', 'T', 'F', 'L', 'S', 'H', '1' };
const size_t kFooter = 24;

void PutU32(std::string& s, uint32_t v) { for (int i = 0; i < 4; ++i) s += static_cast<char>((v >> (8 * i)) & 0xFF); }
void PutU64(std::string& s, uint64_t v) { for (int i = 0; i < 8; ++i) s += static_cast<char>((v >> (8 * i)) & 0xFF); }
uint64_t GetLE(const std::string& s, size_t o, int n) {
	uint64_t v = 0;
	for (int i = n - 1; i >= 0; --i) v = (v << 8) | static_cast<unsigned char>(s[o + static_cast<size_t>(i)]);
	return v;
}

bool ReadFile(const std::string& path, std::string& out) {
	std::ifstream in(fs::u8path(path), std::ios::binary);
	if (!in) return false;
	std::ostringstream ss;
	ss << in.rdbuf();
	out = ss.str();
	return true;
}

#ifdef _WIN32
std::wstring Widen(const std::string& s) {
	int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
	std::wstring w(static_cast<size_t>(n > 0 ? n : 1), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
	w.resize(wcslen(w.c_str()));
	return w;
}
std::string Narrow(const std::wstring& w) {
	int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
	std::string s(static_cast<size_t>(n > 0 ? n : 1), '\0');
	WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &s[0], n, nullptr, nullptr);
	s.resize(strlen(s.c_str()));
	return s;
}
bool ProcessAlive(unsigned long pid) {
	HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
	if (!h) return false;
	bool alive = WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
	CloseHandle(h);
	return alive;
}
#endif

} // namespace

bool SplitEmbedded(const std::string& file, std::string& program, std::string& payload) {
	program = file;
	payload.clear();
	if (file.size() < kFooter) return false;
	size_t f = file.size() - kFooter;
	if (std::memcmp(file.data() + f, kMagic, 8) != 0) return false;
	uint64_t len = GetLE(file, f + 8, 8);
	uint32_t crc = static_cast<uint32_t>(GetLE(file, f + 16, 4));
	if (len > f) return false;
	payload = file.substr(static_cast<size_t>(f - len), static_cast<size_t>(len));
	if (Crc32(payload) != crc) { payload.clear(); return false; }
	program = file.substr(0, static_cast<size_t>(f - len));
	return true;
}

EmbeddedStore::EmbeddedStore() : path_(ExecutablePath()) {}

EmbeddedStore::~EmbeddedStore() { ReleaseInstanceLock(); }

std::string EmbeddedStore::ExecutablePath() {
#ifdef _WIN32
	std::wstring buf(32768, L'\0');
	DWORD n = GetModuleFileNameW(nullptr, &buf[0], static_cast<DWORD>(buf.size()));
	buf.resize(n);
	return Narrow(buf);
#elif defined(__APPLE__)
	char buf[PATH_MAX];
	uint32_t size = sizeof(buf);
	if (_NSGetExecutablePath(buf, &size) != 0) return std::string();
	char real[PATH_MAX];
	return realpath(buf, real) ? std::string(real) : std::string(buf);
#else
	char buf[PATH_MAX];
	ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
	if (n <= 0) return std::string();
	buf[n] = '\0';
	return buf;
#endif
}

const char* EmbeddedStore::MethodDescription() {
#ifdef _WIN32
	return "Windows: rename running image, write new executable, delete old image after exit";
#else
	return "POSIX: write new executable and atomically rename it over the old one";
#endif
}

bool EmbeddedStore::Load(std::string& err) {
	std::string file, payload;
	if (path_.empty() || !ReadFile(path_, file)) {
		err = "cannot read own executable " + path_;
		return false;
	}
	state = mj::Value::MakeObject();
	blobs.clear();
	dataSize_ = 0;
	if (!SplitEmbedded(file, program_, payload)) return true;   // no data yet: brand-new device
	dataSize_ = payload.size() + kFooter;
	if (payload.size() < 4) return true;
	uint32_t jsonLen = static_cast<uint32_t>(GetLE(payload, 0, 4));
	if (4ull + jsonLen > payload.size()) { err = "embedded data is corrupt"; return false; }
	mj::Value doc;
	if (!mj::Value::parse(payload.substr(4, jsonLen), doc)) { err = "embedded data is corrupt"; return false; }
	if (doc["state"].isObject()) state = doc["state"];
	size_t offset = 4 + jsonLen;
	for (const auto& b : doc["blobs"].items()) {
		size_t size = static_cast<size_t>(b["size"].asInt());
		if (offset + size > payload.size()) { err = "embedded blob is truncated"; return false; }
		blobs[b["name"].asString()] = payload.substr(offset, size);
		offset += size;
	}
	return true;
}

std::string EmbeddedStore::BuildPayload() const {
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
	std::string payload;
	PutU32(payload, static_cast<uint32_t>(json.size()));
	payload += json;
	for (const auto& kv : blobs) payload += kv.second;
	return payload;
}

bool EmbeddedStore::Save(std::string& err) {
	std::string payload = BuildPayload();
	std::string image = program_;
	image += payload;
	image.append(kMagic, 8);
	PutU64(image, payload.size());
	PutU32(image, Crc32(payload));
	PutU32(image, 0);
	if (!WriteImage(image, err)) return false;
	dataSize_ = payload.size() + kFooter;
	return true;
}

bool EmbeddedStore::ReplaceProgram(const std::string& program, std::string& err) {
	std::string old = program_;
	std::string plain, payload;
	SplitEmbedded(program, plain, payload);           // firmware files never carry device data
	program_ = plain;
	if (Save(err)) return true;
	program_ = old;
	return false;
}

bool EmbeddedStore::Erase(std::string& err) {
	if (!WriteImage(program_, err)) return false;
	state = mj::Value::MakeObject();
	blobs.clear();
	dataSize_ = 0;
	return true;
}

bool EmbeddedStore::VerifyBlob(const std::string& name, uint32_t crc, std::string& err) const {
	EmbeddedStore check;
	check.path_ = path_;
	if (!check.Load(err)) return false;
	auto it = check.blobs.find(name);
	if (it == check.blobs.end()) { err = "blob " + name + " missing after write"; return false; }
	if (Crc32(it->second) != crc) { err = "blob " + name + " CRC mismatch after write"; return false; }
	return true;
}

bool EmbeddedStore::Clone(const std::string& path, std::string& err) {
	std::string file, program, payload;
	if (!ReadFile(ExecutablePath(), file)) { err = "cannot read own executable"; return false; }
	SplitEmbedded(file, program, payload);
	std::ofstream out(fs::u8path(path), std::ios::binary | std::ios::trunc);
	out.write(program.data(), static_cast<std::streamsize>(program.size()));
	if (!out) { err = "cannot write " + path; return false; }
	out.close();
#ifndef _WIN32
	chmod(path.c_str(), 0755);
#endif
	return true;
}

#ifdef _WIN32

bool EmbeddedStore::WriteImage(const std::string& image, std::string& err) {
	std::wstring exe = Widen(path_);
	std::wstring tmp = exe + L".new~" + std::to_wstring(GetCurrentProcessId());
	HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE) { err = "cannot create " + Narrow(tmp); return false; }
	DWORD written = 0;
	BOOL ok = WriteFile(h, image.data(), static_cast<DWORD>(image.size()), &written, nullptr) && written == image.size();
	FlushFileBuffers(h);
	CloseHandle(h);
	if (!ok) { DeleteFileW(tmp.c_str()); err = "write failed"; return false; }

	if (MoveFileExW(tmp.c_str(), exe.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
	DWORD e = GetLastError();
	if (e == ERROR_ACCESS_DENIED || e == ERROR_SHARING_VIOLATION) {
		// the executable is a running image: move it aside, put the new file in its place
		std::wstring old = exe + L".old~" + std::to_wstring(GetCurrentProcessId()) + L"~" + std::to_wstring(GetTickCount64());
		if (MoveFileExW(exe.c_str(), old.c_str(), 0)) {
			if (MoveFileExW(tmp.c_str(), exe.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
				SetFileAttributesW(old.c_str(), FILE_ATTRIBUTE_HIDDEN);
				if (renamedRunningImage_) {
					DeleteFileW(Widen(oldImage_).c_str());     // a previous replacement (not running) - remove now
				}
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

bool EmbeddedStore::AcquireInstanceLock(std::string& err) {
	std::wstring name = Widen(path_);
	for (auto& c : name) c = static_cast<wchar_t>(towlower(c));
	size_t h = std::hash<std::wstring>{}(name);
	std::wstring mutexName = L"Local\\iot-client-" + std::to_wstring(h);
	HANDLE m = CreateMutexW(nullptr, FALSE, mutexName.c_str());
	if (!m) { err = "cannot create instance lock"; return false; }
	if (GetLastError() == ERROR_ALREADY_EXISTS) {
		CloseHandle(m);
		err = "this device (" + path_ + ") is already running - copy the executable (or use --clone) to simulate another device";
		return false;
	}
	mutex_ = m;
	return true;
}

void EmbeddedStore::ReleaseInstanceLock() {
	if (mutex_) { CloseHandle(static_cast<HANDLE>(mutex_)); mutex_ = nullptr; }
}

void EmbeddedStore::CleanupLeftovers() {
	fs::path exe = fs::u8path(ExecutablePath());
	std::error_code ec;
	std::vector<std::pair<unsigned long, fs::path>> waiting;
	for (const auto& entry : fs::directory_iterator(exe.parent_path(), ec)) {
		std::wstring name = entry.path().filename().wstring();
		std::wstring prefixOld = exe.filename().wstring() + L".old~";
		std::wstring prefixNew = exe.filename().wstring() + L".new~";
		bool isOld = name.rfind(prefixOld, 0) == 0, isNew = name.rfind(prefixNew, 0) == 0;
		if (!isOld && !isNew) continue;
		unsigned long pid = std::wcstoul(name.c_str() + prefixOld.size(), nullptr, 10);
		if (pid == GetCurrentProcessId()) continue;
		if (ProcessAlive(pid)) waiting.emplace_back(pid, entry.path());
		else fs::remove(entry.path(), ec);
	}
	if (waiting.empty()) return;
	// e.g. the previous process is still exiting after an executable swap
	std::thread([waiting] {
		for (const auto& w : waiting) {
			HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, w.first);
			if (h) { WaitForSingleObject(h, 30000); CloseHandle(h); }
			for (int i = 0; i < 20 && fs::exists(w.second); ++i) {
				std::error_code e2;
				SetFileAttributesW(w.second.c_str(), FILE_ATTRIBUTE_NORMAL);
				if (fs::remove(w.second, e2)) break;
				std::this_thread::sleep_for(std::chrono::milliseconds(250));
			}
		}
	}).detach();
}

void EmbeddedStore::SpawnReaperIfNeeded() {
	if (oldImage_.empty()) return;
	std::wstring exe = Widen(path_);
	std::wstring cmd = L"\"" + exe + L"\" --reap " + std::to_wstring(GetCurrentProcessId()) + L" \"" + Widen(oldImage_) + L"\"";
	STARTUPINFOW si{};
	si.cb = sizeof(si);
	PROCESS_INFORMATION pi{};
	if (CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW | DETACHED_PROCESS, nullptr, nullptr, &si, &pi)) {
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
	}
}

bool EmbeddedStore::Restart(const std::vector<std::string>& args, std::string& err) {
	(void)args;
	ReleaseInstanceLock();                       // the new process takes the device over
	std::wstring exe = Widen(path_);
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

int EmbeddedStore::RunReaper(const std::string& pid, const std::string& file) {
	HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, std::stoul(pid));
	if (h) { WaitForSingleObject(h, 60000); CloseHandle(h); }
	std::wstring path = Widen(file);
	for (int i = 0; i < 40; ++i) {
		SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
		if (DeleteFileW(path.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND) return 0;
		Sleep(250);
	}
	return 1;
}

#else  // POSIX

bool EmbeddedStore::WriteImage(const std::string& image, std::string& err) {
	fs::path exe(path_);
	std::string tmp = (exe.parent_path() / ("." + exe.filename().string() + ".tmp" + std::to_string(getpid()))).string();
	struct stat st{};
	mode_t mode = stat(path_.c_str(), &st) == 0 ? (st.st_mode & 07777) : 0755;
	int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
	if (fd < 0) { err = "cannot create " + tmp; return false; }
	size_t done = 0;
	while (done < image.size()) {
		ssize_t n = write(fd, image.data() + done, image.size() - done);
		if (n <= 0) break;
		done += static_cast<size_t>(n);
	}
	bool ok = done == image.size() && fsync(fd) == 0;
	fchmod(fd, mode);
	close(fd);
	if (!ok || rename(tmp.c_str(), path_.c_str()) != 0) {
		unlink(tmp.c_str());
		err = "cannot replace executable";
		return false;
	}
	// keep holding the instance lock on the new file
	if (lockFd_ >= 0) {
		int fd2 = open(path_.c_str(), O_RDONLY | O_CLOEXEC);
		if (fd2 >= 0 && flock(fd2, LOCK_EX | LOCK_NB) == 0) { close(lockFd_); lockFd_ = fd2; }
		else if (fd2 >= 0) close(fd2);
	}
	return true;
}

bool EmbeddedStore::AcquireInstanceLock(std::string& err) {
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

void EmbeddedStore::ReleaseInstanceLock() {
	if (lockFd_ >= 0) { close(lockFd_); lockFd_ = -1; }
}

void EmbeddedStore::CleanupLeftovers() {
	fs::path exe(ExecutablePath());
	std::error_code ec;
	std::string prefix = "." + exe.filename().string() + ".tmp";
	for (const auto& entry : fs::directory_iterator(exe.parent_path(), ec)) {
		std::string name = entry.path().filename().string();
		if (name.rfind(prefix, 0) != 0) continue;
		pid_t pid = static_cast<pid_t>(std::atoi(name.c_str() + prefix.size()));
		if (pid > 0 && pid != getpid() && kill(pid, 0) != 0) fs::remove(entry.path(), ec);
	}
}

void EmbeddedStore::SpawnReaperIfNeeded() {}

int EmbeddedStore::RunReaper(const std::string&, const std::string&) { return 0; }

bool EmbeddedStore::Restart(const std::vector<std::string>& args, std::string& err) {
    ReleaseInstanceLock();
    std::vector<char*> argv;
    for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    std::fflush(stdout);
    execv(path_.c_str(), argv.data());          // only returns on failure
    err = std::string("execv failed: ") + std::strerror(errno);
    return false;
}

#endif
