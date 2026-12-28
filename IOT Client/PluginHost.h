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

// What is persisted for an installed plugin (in the device's embedded data): enough to reload it
// on the next start without asking the manager again.
struct PluginRecord {
    std::string name;       // unique plugin name (see PluginHost::ValidName), key for install/remove
    std::string version;    // version string supplied by the manager (informational, reported back)
    std::string image;      // plugin binary
};

// Loads, starts, polls and unloads plugins for one device. Owns all loaded libraries; not
// copyable because each Plugin holds OS handles and temp files. Use from one thread only.
class PluginHost {
public:
    // 'deviceId' is passed to every plugin as "device_id" in the host JSON. Loads nothing yet.
    explicit PluginHost(std::string deviceId);
    // Stops and unloads all plugins and deletes their temp files / data dirs (UnloadAll()).
    ~PluginHost();
    PluginHost(const PluginHost&) = delete;
    PluginHost& operator=(const PluginHost&) = delete;

    // "windows-x64", "linux-arm64", "macos-arm64", ...
    // Determined at compile time from the OS / CPU macros; "<os>-unknown" for other CPUs.
    static std::string HostPlatform();
    // True if a plugin built for 'pluginPlatform' can run on this host
    // (delegates to iot::BinaryPlatformMatches in IotBinary.h).
    static bool PlatformMatches(const std::string& pluginPlatform);
    // True if 'name' is safe to use in file names: 1-64 chars, starts alphanumeric, then only
    // letters, digits, '_', '.' or '-'. Prevents path tricks such as "../x".
    static bool ValidName(const std::string& name);
    // Removes temporary plugin files / scratch directories left by crashed runs.
    // Scans the temp directory for "iot-plugin-<pid>-*" entries whose <pid> is no longer running
    // (never touches this process's own files). Errors are ignored.
    static void CleanupStale();

    // Loads and starts each record (typically at boot). Records with an invalid name or empty
    // image are skipped; plugins that fail are still kept in the list with status "error" so
    // the failure is reported in the heartbeat. Does not return errors.
    void LoadAll(const std::vector<PluginRecord>& records);
    // Installs or upgrades a plugin; the previous version keeps running if the new one fails.
    // 'image' = plugin binary for this platform. Returns false with 'err' set if the name is
    // invalid, the library cannot be loaded / is not a plugin, or iot_plugin_start fails; in the
    // last case the old version (if any) is reloaded and restarted. Does not persist anything -
    // the caller saves Records() afterwards.
    bool Install(const std::string& name, const std::string& version, const std::string& image, std::string& err);
    // Stops, unloads and forgets the plugin 'name'. Removing an unknown plugin is not an error.
    // Currently always returns true ('err' is unused, kept for a uniform interface).
    bool Remove(const std::string& name, std::string& err);
    // Stops and unloads every plugin and clears the list.
    void UnloadAll();

    // Copies of the records of all known plugins (including failed ones), for persisting.
    std::vector<PluginRecord> Records() const;
    // [{name, version, status, message, telemetry{}}] for the heartbeat
    // Calls iot_plugin_poll on every running plugin; output that is not a JSON object or does
    // not fit the 2 KB buffer is replaced by an empty telemetry object.
    mj::Value Report();

private:
    // Runtime state of one plugin (loaded library + its OS resources).
    struct Plugin {
        PluginRecord rec;                       // name/version/binary this plugin was loaded from
        void* handle = nullptr;                 // HMODULE (Windows) or dlopen handle; null when not loaded
        iot_plugin_start_fn start = nullptr;    // required export, resolved in Open()
        iot_plugin_poll_fn poll = nullptr;      // optional export (null = no telemetry)
        iot_plugin_stop_fn stop = nullptr;      // optional export, called before unloading
        std::string status;     // running | error
                                // ("stopped" after Close(); empty while opened but not started)
        std::string message;    // plugin description when OK, otherwise the last error text
        std::string tempFile;   // Windows: loaded temporary copy
                                // (deleted in Close(); a loaded DLL cannot be deleted earlier)
        int memfd = -1;         // Linux: anonymous memory file
                                // (backs the dlopen'ed image; closed in Close())
        std::string dataDir;    // scratch directory passed as "data_dir"; removed in Close()
    };

    // Loads p.rec.image as a shared library (platform-specific, see file header), resolves the
    // exports and checks the API version. On success p.handle/start/poll/stop are set and
    // p.message holds the description. On failure 'err' is set, everything is cleaned up
    // (Close()) and false is returned. Does not call iot_plugin_start.
    bool Open(Plugin& p, std::string& err);
    // Creates the plugin's data dir and calls iot_plugin_start with the host JSON. Sets
    // p.status to "running", or to "error" (with 'err' and p.message) on a non-zero return code.
    // On failure the library stays loaded - the caller decides whether to Close() it.
    bool Start(Plugin& p, std::string& err);
    // Calls iot_plugin_stop (if running), unloads the library and deletes the temp file / memfd
    // and data dir. Sets status "stopped". Safe to call on a partially opened or closed plugin;
    // p.rec is kept so the plugin can be reopened (used by the rollback in Install()).
    void Close(Plugin& p);

    std::string deviceId_;          // passed to plugins as "device_id"
    std::vector<Plugin> plugins_;   // all known plugins, in load/install order
    unsigned counter_ = 0;          // makes temp library names unique when the same plugin is reloaded
};
