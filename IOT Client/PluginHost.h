// PluginHost.h : runs manager-installed plugins (shared libraries, see IotPluginApi.h) from memory.
// Plugin binaries are kept in the device's embedded data; nothing is stored next to the executable.
//   Linux   : loaded from an anonymous memory file (memfd_create), never touches the disk
//   macOS   : written to a temporary file that is unlinked right after dlopen
//   Windows : written to a temporary file that exists only while the plugin is loaded
// Each plugin gets a temporary scratch directory (data_dir) that is removed when it is unloaded.
#pragma once

#include <string>
#include <vector>

#include "../Common/IotPluginApi.h"
#include "../Common/MiniJson.h"

struct PluginRecord {
    std::string name;
    std::string version;
    std::string image;      // plugin binary
};

class PluginHost {
public:
    explicit PluginHost(std::string deviceId);
    ~PluginHost();
    PluginHost(const PluginHost&) = delete;
    PluginHost& operator=(const PluginHost&) = delete;

    // "windows-x64", "linux-arm64", "macos-arm64", ...
    static std::string HostPlatform();
    static bool PlatformMatches(const std::string& pluginPlatform);
    static bool ValidName(const std::string& name);
    // Removes temporary plugin files / scratch directories left by crashed runs.
    static void CleanupStale();

    void LoadAll(const std::vector<PluginRecord>& records);
    // Installs or upgrades a plugin; the previous version keeps running if the new one fails.
    bool Install(const std::string& name, const std::string& version, const std::string& image, std::string& err);
    bool Remove(const std::string& name, std::string& err);
    void UnloadAll();

    std::vector<PluginRecord> Records() const;
    // [{name, version, status, message, telemetry{}}] for the heartbeat
    mj::Value Report();

private:
    struct Plugin {
        PluginRecord rec;
        void* handle = nullptr;
        iot_plugin_start_fn start = nullptr;
        iot_plugin_poll_fn poll = nullptr;
        iot_plugin_stop_fn stop = nullptr;
        std::string status;     // running | error
        std::string message;
        std::string tempFile;   // Windows: loaded temporary copy
        int memfd = -1;         // Linux: anonymous memory file
        std::string dataDir;
    };

    bool Open(Plugin& p, std::string& err);
    bool Start(Plugin& p, std::string& err);
    void Close(Plugin& p);

    std::string deviceId_;
    std::vector<Plugin> plugins_;
    unsigned counter_ = 0;
};
