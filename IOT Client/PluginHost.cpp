// PluginHost.cpp : see PluginHost.h
#ifndef _WIN32
#ifndef _GNU_SOURCE
#define _GNU_SOURCE   // memfd_create
#endif
#endif
#include "PluginHost.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <system_error>

#include "../Common/IotBinary.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

// File-local helpers (internal linkage).
namespace {

// File extension of shared libraries on this platform; used for the temporary plugin file name
// (some loaders, e.g. LoadLibrary, care about the extension).
#if defined(_WIN32)
const char* kExt = ".dll";
#elif defined(__APPLE__)
const char* kExt = ".dylib";
#else
const char* kExt = ".so";
#endif

// Returns the current process ID (portable wrapper around GetCurrentProcessId / getpid).
unsigned long CurrentPid() {
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return static_cast<unsigned long>(getpid());
#endif
}

// True if a process with this PID is still running.
//   Windows: opens the process and checks it has not exited (false if it cannot be opened).
//   POSIX:   kill(pid, 0) probes existence without sending a signal (EPERM counts as dead here).
bool PidAlive(unsigned long pid) {
#ifdef _WIN32
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!h) return false;
    bool alive = WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
    CloseHandle(h);
    return alive;
#else
    return kill(static_cast<pid_t>(pid), 0) == 0;
#endif
}

// temporary names: iot-plugin-<pid>-<name>-<n>.<ext> / iot-plugin-<pid>-<name>.data
// Returns "iot-plugin-<pid>-". Embedding the PID lets CleanupStale() tell whose files they are.
std::string TempPrefix() { return "iot-plugin-" + std::to_string(CurrentPid()) + "-"; }

#ifdef _WIN32
// Windows: returns GetLastError() as "<system message> (error <code>)", trailing newline trimmed.
// Must be called right after the failing API, before anything else changes the last error.
std::string LastErrorText() {
    DWORD code = GetLastError();
    char buf[256] = { 0 };
    FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0, buf, sizeof(buf), nullptr);
    std::string s = buf;
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    return s + " (error " + std::to_string(code) + ")";
}
#endif

// Looks up exported symbol 'name' in library 'h' (GetProcAddress / dlsym); null if not exported.
void* LibSym(void* h, const char* name) {
#ifdef _WIN32
    return reinterpret_cast<void*>(GetProcAddress(reinterpret_cast<HMODULE>(h), name));
#else
    return dlsym(h, name);
#endif
}

// Unloads library 'h' (FreeLibrary / dlclose); does nothing for null.
void LibClose(void* h) {
    if (!h) return;
#ifdef _WIN32
    FreeLibrary(reinterpret_cast<HMODULE>(h));
#else
    dlclose(h);
#endif
}

} // namespace

// Stores the device ID for the plugins' host JSON.
PluginHost::PluginHost(std::string deviceId) : deviceId_(std::move(deviceId)) {}

// Unloads all plugins.
PluginHost::~PluginHost() { UnloadAll(); }

// "<os>-<cpu>" of this build, from compiler macros.
std::string PluginHost::HostPlatform() {
#if defined(_WIN32)
    std::string os = "windows";
#elif defined(__APPLE__)
    std::string os = "macos";
#else
    std::string os = "linux";
#endif
#if defined(_M_X64) || defined(__x86_64__)
    return os + "-x64";
#elif defined(_M_ARM64) || defined(__aarch64__)
    return os + "-arm64";
#elif defined(_M_IX86) || defined(__i386__)
    return os + "-x86";
#elif defined(_M_ARM) || defined(__arm__)
    return os + "-arm";
#else
    return os + "-unknown";
#endif
}

// Can a plugin built for 'pluginPlatform' run here?
bool PluginHost::PlatformMatches(const std::string& pluginPlatform) {
    return iot::BinaryPlatformMatches(pluginPlatform, HostPlatform());
}

// Checks that a plugin name is safe for use in file names.
bool PluginHost::ValidName(const std::string& name) {
    if (name.empty() || name.size() > 64 || !std::isalnum(static_cast<unsigned char>(name[0]))) return false;
    return std::all_of(name.begin(), name.end(), [](unsigned char c) {
        return std::isalnum(c) || c == '_' || c == '.' || c == '-';
    });
}

// Deletes "iot-plugin-<pid>-*" temp entries of processes that no longer run.
void PluginHost::CleanupStale() {
    std::error_code ec;
    // tmp = system temp directory where Open()/Start() create plugin files and data dirs
    fs::path tmp = fs::temp_directory_path(ec);
    if (ec) return;
    for (const auto& entry : fs::directory_iterator(tmp, ec)) {
        std::string name = entry.path().filename().string();
        if (name.rfind("iot-plugin-", 0) != 0) continue;
        // the owner PID follows the 11-character "iot-plugin-" prefix
        unsigned long pid = std::strtoul(name.c_str() + 11, nullptr, 10);
        // skip unparsable names, our own files and files of live processes
        if (pid == 0 || pid == CurrentPid() || PidAlive(pid)) continue;
        std::error_code e2;
        fs::remove_all(entry.path(), e2);
    }
}

// Loads the plugin binary from memory and resolves its exports.
bool PluginHost::Open(Plugin& p, std::string& err) {
    std::error_code ec;
    // tmp = temp directory (unused on Linux, where the library lives in a memfd)
    fs::path tmp = fs::temp_directory_path(ec);
    // base = unique temp file name; the counter avoids clashing with a still-loaded older copy
    std::string base = TempPrefix() + p.rec.name + "-" + std::to_string(++counter_) + kExt;
#if defined(_WIN32)
    // Windows: LoadLibrary needs a real file, and a loaded DLL cannot be deleted, so the hidden
    // temp copy stays until Close()
    p.tempFile = (tmp / base).string();
    {
        std::ofstream out(fs::u8path(p.tempFile), std::ios::binary | std::ios::trunc);
        out.write(p.rec.image.data(), static_cast<std::streamsize>(p.rec.image.size()));
        if (!out) { err = "cannot write temporary plugin file"; return false; }
    }
    SetFileAttributesW(fs::u8path(p.tempFile).c_str(), FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_TEMPORARY);
    // LOAD_WITH_ALTERED_SEARCH_PATH: resolve the plugin's own dependencies relative to its folder
    HMODULE h = LoadLibraryExW(fs::u8path(p.tempFile).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!h) { err = LastErrorText(); fs::remove(fs::u8path(p.tempFile), ec); p.tempFile.clear(); return false; }
    p.handle = reinterpret_cast<void*>(h);
#elif defined(__linux__)
    // Linux: anonymous in-memory file (nothing on disk); the name only shows up in /proc for debugging.
    // MFD_CLOEXEC so the descriptor is not inherited by an execv'd process.
    p.memfd = memfd_create(("iot-plugin-" + p.rec.name).c_str(), MFD_CLOEXEC);
    if (p.memfd < 0) { err = "memfd_create failed"; return false; }
    // done = bytes written so far; write() may be partial, so loop
    size_t done = 0;
    while (done < p.rec.image.size()) {
        ssize_t n = write(p.memfd, p.rec.image.data() + done, p.rec.image.size() - done);
        if (n <= 0) break;
        done += static_cast<size_t>(n);
    }
    // dlopen needs a path: /proc/self/fd/N refers to the memfd. RTLD_NOW reports missing symbols
    // here instead of at call time; RTLD_LOCAL keeps plugin symbols from clashing with each other.
    std::string path = "/proc/self/fd/" + std::to_string(p.memfd);
    p.handle = done == p.rec.image.size() ? dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL) : nullptr;
    if (!p.handle) { const char* e = dlerror(); err = e ? e : "dlopen failed"; close(p.memfd); p.memfd = -1; return false; }
#else
    // macOS (and other POSIX): no memfd, so write a temp file, dlopen it and unlink it at once
    std::string path = (tmp / base).string();
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(p.rec.image.data(), static_cast<std::streamsize>(p.rec.image.size()));
        if (!out) { err = "cannot write temporary plugin file"; return false; }
    }
    p.handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    unlink(path.c_str());                                   // mapped image stays valid
    if (!p.handle) { const char* e = dlerror(); err = e ? e : "dlopen failed"; return false; }
#endif
    // resolve the C ABI exports (see IotPluginApi.h); poll and stop are optional
    auto info = reinterpret_cast<iot_plugin_info_fn>(LibSym(p.handle, "iot_plugin_info"));
    p.start = reinterpret_cast<iot_plugin_start_fn>(LibSym(p.handle, "iot_plugin_start"));
    p.poll = reinterpret_cast<iot_plugin_poll_fn>(LibSym(p.handle, "iot_plugin_poll"));
    p.stop = reinterpret_cast<iot_plugin_stop_fn>(LibSym(p.handle, "iot_plugin_stop"));
    // pi = plugin's static info block (owned by the plugin, valid while the library is loaded)
    const IotPluginInfo* pi = info ? info() : nullptr;
    if (!pi || !p.start) {
        err = "not an IOT plugin (missing iot_plugin_info / iot_plugin_start)";
    } else if (pi->api_version != IOT_PLUGIN_API_VERSION) {
        err = "unsupported plugin API version " + std::to_string(pi->api_version);
    } else {
        p.message = pi->description ? pi->description : "";
        return true;
    }
    // failure: clear the status so Close() does not call iot_plugin_stop on a never-started plugin
    p.status.clear();
    Close(p);
    return false;
}

// Creates the data dir and calls iot_plugin_start.
bool PluginHost::Start(Plugin& p, std::string& err) {
    std::error_code ec;
    // per-plugin scratch dir "<temp>/iot-plugin-<pid>-<name>.data"; creation errors are ignored
    p.dataDir = (fs::temp_directory_path(ec) / (TempPrefix() + p.rec.name + ".data")).string();
    fs::create_directories(fs::u8path(p.dataDir), ec);
    // host JSON handed to the plugin: {"device_id", "data_dir", "platform"}
    mj::Value host = mj::Value::MakeObject();
    host["device_id"] = deviceId_;
    host["data_dir"] = p.dataDir;
    host["platform"] = HostPlatform();
    int rc = p.start(host.dump().c_str());
    if (rc != 0) {
        err = "iot_plugin_start returned " + std::to_string(rc);
        p.status = "error";
        p.message = err;
        return false;
    }
    p.status = "running";
    return true;
}

// Stops and unloads a plugin and removes its temp resources.
void PluginHost::Close(Plugin& p) {
    // only a successfully started plugin gets iot_plugin_stop
    if (p.handle && p.status == "running" && p.stop) p.stop();
    LibClose(p.handle);
    p.handle = nullptr;
    p.status = "stopped";
    std::error_code ec;
    // the temp DLL can only be deleted after FreeLibrary; the memfd only after dlclose
#ifdef _WIN32
    if (!p.tempFile.empty()) { fs::remove(fs::u8path(p.tempFile), ec); p.tempFile.clear(); }
#else
    if (p.memfd >= 0) { close(p.memfd); p.memfd = -1; }
#endif
    if (!p.dataDir.empty()) { fs::remove_all(fs::u8path(p.dataDir), ec); p.dataDir.clear(); }
}

// Loads and starts all persisted plugins; failures are kept with status "error".
void PluginHost::LoadAll(const std::vector<PluginRecord>& records) {
    for (const auto& r : records) {
        if (!ValidName(r.name) || r.image.empty()) continue;
        Plugin p;
        p.rec = r;
        std::string err;
        if (!Open(p, err) || !Start(p, err)) {
            // Open() cleans up after itself; a Start() failure leaves the library loaded
            if (p.handle) Close(p);
            p.status = "error";
            p.message = err;
        }
        plugins_.push_back(std::move(p));
    }
}

// Installs/upgrades a plugin with rollback to the previous version on start failure.
bool PluginHost::Install(const std::string& name, const std::string& version, const std::string& image, std::string& err) {
    if (!ValidName(name)) { err = "invalid plugin name"; return false; }
    // fresh = the new version; loading it first catches bad binaries while the old one still runs
    Plugin fresh;
    fresh.rec = { name, version, image };
    if (!Open(fresh, err)) return false;

    // existing = currently installed version of the same plugin (end() for a new install)
    auto existing = std::find_if(plugins_.begin(), plugins_.end(), [&](const Plugin& p) { return p.rec.name == name; });
    // stop the old version before starting the new one (both may use the same devices/resources)
    if (existing != plugins_.end()) Close(*existing);
    if (!Start(fresh, err)) {
        Close(fresh);
        if (existing != plugins_.end()) {                     // roll back to the previous version
            // Close() kept existing->rec, so the old binary can be reloaded from memory;
            // errors here are ignored and show up as that plugin's status in Report()
            std::string e2;
            if (Open(*existing, e2)) Start(*existing, e2);
        }
        return false;
    }
    // success: the new version replaces the old entry in place (keeping list order) or is appended
    if (existing != plugins_.end()) *existing = std::move(fresh);
    else plugins_.push_back(std::move(fresh));
    return true;
}

// Stops, unloads and forgets a plugin.
bool PluginHost::Remove(const std::string& name, std::string& err) {
    (void)err;
    auto it = std::find_if(plugins_.begin(), plugins_.end(), [&](const Plugin& p) { return p.rec.name == name; });
    if (it == plugins_.end()) return true;
    Close(*it);
    plugins_.erase(it);
    return true;
}

// Closes every plugin and empties the list.
void PluginHost::UnloadAll() {
    for (auto& p : plugins_) Close(p);
    plugins_.clear();
}

// Records of all plugins for persisting.
std::vector<PluginRecord> PluginHost::Records() const {
    std::vector<PluginRecord> out;
    for (const auto& p : plugins_) out.push_back(p.rec);
    return out;
}

// Builds the heartbeat plugin report, polling running plugins for telemetry.
mj::Value PluginHost::Report() {
    mj::Value arr = mj::Value::MakeArray();
    for (auto& p : plugins_) {
        mj::Value item = mj::Value::MakeObject();
        item["name"] = p.rec.name;
        item["version"] = p.rec.version;
        item["status"] = p.status;
        item["message"] = p.message;
        mj::Value telemetry = mj::Value::MakeObject();
        if (p.status == "running" && p.poll) {
            // buf = output buffer for the plugin's telemetry JSON; n = bytes written (<0 = error)
            char buf[2048] = { 0 };
            int n = p.poll(buf, static_cast<int>(sizeof(buf)));
            mj::Value parsed;
            // accept only a complete (n < size leaves room for NUL) JSON object; else keep {}
            if (n > 0 && n < static_cast<int>(sizeof(buf)) && mj::Value::parse(std::string(buf, static_cast<size_t>(n)), parsed) &&
                parsed.isObject())
                telemetry = parsed;
        }
        item["telemetry"] = telemetry;
        arr.push(item);
    }
    return arr;
}
