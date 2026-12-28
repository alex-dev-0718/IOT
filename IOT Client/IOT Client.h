// IOT Client.h : cross-platform IoT device simulator (Windows / Linux / macOS).
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../Common/IotDiscovery.h"
#include "../Common/MiniJson.h"
#include "EmbeddedStore.h"
#include "PluginHost.h"

// Start-up configuration of the client. Filled once in main() from client.conf (or --config <file>)
// and then overridden by command-line options; it is not persisted and never changes at run time.
struct ClientConfig {
    std::vector<std::string> servers;            // optional: preferred server endpoints (full URLs, e.g. http://host/server.php), tried first; --server replaces the config list
    bool autoScan = true;                        // scan this machine / local network when nothing else answers (config auto_scan, --no-scan)
    bool scanSubnet = true;                      // false: auto scan only this machine (config scan_subnet, --local-scan-only)
    std::vector<int> scanPorts;                  // TCP ports probed by the scan; empty = defaults (80, 8080, 8081, 443)
    std::vector<std::string> scanPaths;          // URL paths probed on each host; empty = defaults (/iot/server.php, /server.php)
    bool bootstrapOverride = false;              // true: use 'bootstrap' instead of the built-in list (set by config 'bootstrap', --bootstrap, --no-bootstrap)
    std::vector<std::string> bootstrap;          // internet rendezvous entries (see IotBootstrap.h); empty with override = no bootstrap at all
    std::string deviceKey = "CHANGE_ME_DEVICE_KEY"; // shared API key sent as X-Api-Key header on every request (config 'key', --key)
    std::string importState;                     // old-style state file to migrate into the executable (--import-state); empty = no migration
    std::string tag;                              // initial tag, used only when the device has no tag yet (manager may override it)
    std::string firmware = "1.0.0";               // firmware version reported on first start (ignored once a version is stored)
    bool insecureTls = false;                    // true: accept self-signed / invalid HTTPS certificates (--insecure)
    int timeoutMs = 8000;                        // HTTP request timeout in milliseconds (config timeout_ms, minimum 1000)
};

// Persistent device data. Loaded from / saved to the EmbeddedStore inside the executable
// (LoadState / SaveState); only the main thread touches it (the console uses Snapshot instead).
struct DeviceState {
    std::string deviceId;                    // unique id "DEV-" + 12 hex digits, generated on first start
    std::string tag;                         // free text label; initial value from config, later set by the manager via heartbeat replies
    std::string firmware;                    // currently installed firmware version, updated by successful upgrades
    std::vector<std::string> knownServers;   // discovered servers, remembered across restarts (tried before scanning)
    std::vector<PluginRecord> plugins;       // installed plugins (name, version, binary image), reloaded at startup
    std::string paramsJson = "{}";          // firmware parameters as a JSON object (e.g. low_voltage_limit), set by upgrades; used for alarms
};

// One simulated IoT device. Owns the configuration, the persistent state, the server connection,
// the plugin host and the console thread. Run() is the whole device life cycle; all methods except
// ConsoleLoop/ConsoleCommand run on the main thread.
class IotDevice {
public:
    // Thread-safe copy of the device state used by the console thread.
    // The main thread refreshes snap_ after every successful heartbeat while holding snapMutex_;
    // the console thread copies it under the same mutex and then works on its private copy.
    struct Snapshot {
        // server: connected endpoint URL (empty = not connected yet); deviceId/tag/firmware: as in DeviceState;
        // localIp: this machine's address towards the server; pluginsJson: PluginHost::Report() as JSON array;
        // paramsJson: firmware parameters JSON object; flashJson: the store's "flash" object (banks + active bank).
        std::string server, deviceId, tag, firmware, localIp, pluginsJson, paramsJson, flashJson;
        size_t embeddedBytes = 0;                       // size of the data appended to the executable, in bytes
        std::vector<std::string> knownServers, alarms;  // remembered server URLs; currently active alarm names (e.g. LOW_VOLTAGE)
        double voltage = 0.0, current = 0.0;            // last sensor readings in volts / amperes
    };

    // Creates the device from the parsed configuration.
    // cfg  - start-up configuration (moved in); used to set up the ServerLocator scan options.
    // args - full command line (argv[0] included, --import-state removed) used to relaunch after an executable upgrade.
    // Does not touch the network or the embedded data; that happens in Run().
    IotDevice(ClientConfig cfg, std::vector<std::string> args);
    // Main life cycle: takes the single-instance lock, loads the embedded state, loads plugins, then loops
    // discover -> heartbeat -> sleep(poll interval) until stopped, uninstalled or a restart is requested.
    // Returns the process exit code: 0 ok, 2 state/config error, 3 another instance runs, 4 restart failed.
    // On POSIX a successful restart exec()s the new program and does not return.
    int Run();
    // Asks the main loop (and long operations such as downloads) to stop. Async-signal-safe: only sets
    // the atomic s_stop flag; called from the SIGINT/SIGTERM handler.
    static void RequestStop() { s_stop = true; }

private:
    // Finds a reachable server through the ServerLocator (configured, known, bootstrap, scan; the last failed
    // server is tried last). On success sets server_ and pollInterval_, resets failures_ and saves the
    // updated known-server list. Returns false when no server answered (server_ stays unchanged).
    bool Discover();
    // Sends one heartbeat (identity, IP, platform, sensors, plugins, params, alarms, upgrade methods) to server_.
    // Applies tag/poll-interval changes from the reply, refreshes the console Snapshot, sends a pending
    // "installed" report left by an executable upgrade, starts the console if requested and executes all
    // queued commands (synchronously, may take long). Returns false if the HTTP request failed.
    bool Heartbeat();
    // Performs one HTTP request against server_ with the device API key.
    // method - "GET"/"POST"; action - server action name (e.g. "heartbeat"); query - extra URL query ("a=1&b=2" or empty);
    // body   - JSON request body (empty = none); json - receives the parsed reply (may be nullptr);
    // raw    - if non-null and the server answers HTTP 200, receives the raw body instead (binary download chunks).
    // Returns true on success: transport OK and either raw received or the JSON reply has "ok": true. Logs failures.
    bool Api(const std::string& method, const std::string& action, const std::string& query,
             const std::string& body, mj::Value* json, std::string* raw = nullptr);
    // Dispatches one command object from the heartbeat reply ({id, type, ...}) to the matching Do* method.
    // Known types: upgrade, uninstall, install_plugin, remove_plugin; unknown types are logged and ignored.
    void HandleCommand(const mj::Value& cmd);
    // Firmware upgrade: downloads, CRC-checks and installs a firmware image, reporting progress to the server.
    // commandId - server command id used in progress reports; fw - descriptor {id, size, crc32, version};
    // params    - optional JSON object of firmware parameters applied together with the firmware;
    // method    - "flash", "ab", "exe-swap" (Windows) or "exec-replace" (POSIX); empty = "flash".
    // On failure the old firmware/params are kept. Executable methods set restartRequested_ instead of finishing here.
    void DoUpgrade(long long commandId, const mj::Value& fw, const mj::Value& params, std::string method);
    static mj::Value UpgradeMethods();        // platform-dependent firmware upgrade methods: JSON array of {id, name, executable}
    // Migrates an old-style key=value state file (plus "<file>.plugins" folder and "<file>.firmware.bin")
    // into the embedded store, saves it and deletes the old files. A missing file is not an error (already
    // imported). Returns false and sets err if the file cannot be read or the executable cannot be written.
    bool ImportState(const std::string& file, std::string& err);
    // Copies state_ (identity, params, known servers, plugin list + plugin images as "plugin:<name>" blobs)
    // into store_ in memory only; SaveState() or ReplaceProgram() then writes it out.
    void FillStore();
    // Compares voltage (V) / current (A) with the *_limit firmware parameters and returns the names of the
    // active alarms. Logs an entry whenever an alarm starts or clears and updates alarms_.
    std::vector<std::string> EvaluateAlarms(double voltage, double current);
    // Uninstall command: unloads plugins, erases the embedded data and sets uninstalled_ so Run() exits.
    void DoUninstall(long long commandId);
    // Installs (or replaces) a plugin: validates the descriptor {name, version, platform, id, size, crc32},
    // downloads it, checks the CRC, loads it via PluginHost and persists it. Reports progress for each step.
    void DoInstallPlugin(long long commandId, const mj::Value& plugin);
    // Stops and removes the named plugin, persists the new plugin list and reports the result.
    void DoRemovePlugin(long long commandId, const std::string& name);
    // Downloads a binary image in chunks via repeated GET <action>?id=&offset=&length= requests.
    // action - "fw_chunk" or "plugin_chunk"; id - server object id; size - expected total size in bytes;
    // image  - receives the data; onProgress(percent, bytesSoFar) is called whenever the percentage changes.
    // Each chunk is retried 3 times; after the 2nd failure the server is re-discovered and the download
    // continues there. Returns true only if exactly 'size' bytes were received and no stop was requested.
    bool Download(const std::string& action, long long id, long long size, std::string& image,
                  const std::function<void(int percent, size_t bytes)>& onProgress);
    // Logs and sends a firmware/uninstall progress report for a command.
    // stage - e.g. downloading, verifying, installing, restarting, installed, failed, uninstalled;
    // percent - 0..100; message - human readable text; firmware - new version (only set on "installed").
    void ReportProgress(long long commandId, const std::string& stage, int percent,
                        const std::string& message, const std::string& firmware = std::string());
    // Same as ReportProgress but for plugin commands (adds plugin name and version to the report).
    void ReportPluginProgress(long long commandId, const std::string& plugin, const std::string& version,
                              const std::string& stage, int percent, const std::string& message);
    // POSTs a progress body to the "progress" action; up to 3 attempts 500 ms apart, failures are only logged.
    void SendProgress(const mj::Value& body);
    // Starts the console thread (ConsoleLoop) after joining a previously finished one; sets consoleActive_.
    void StartConsole();
    // Console thread body: repeatedly POSTs new console lines to "console_sync" and executes the commands the
    // manager typed, until the server reports the session inactive, consoleActive_ is cleared or stop is requested.
    // Reads device data only through a Snapshot copy taken under snapMutex_.
    void ConsoleLoop();
    // Executes one console command line against the snapshot 's' and returns the output lines.
    // Read-only simulation: nothing is executed on the host OS. Runs on the console thread.
    std::vector<std::string> ConsoleCommand(const std::string& line, const Snapshot& s);
    // Produces simulated sensor readings: voltage around 12 V, current around 0.32 A (+0.18 A while busy_),
    // slow sine drift plus noise, rounded to 3 decimals. Outputs via the two reference parameters.
    void SampleSensors(double& voltage, double& current) const;
    // Loads the embedded store into state_ (and plugin images), runs --import-state if requested, creates a
    // device id / default firmware / initial tag when missing and saves if anything changed.
    // Returns false (error printed to stderr) if the data cannot be loaded, imported or saved.
    bool LoadState();
    // FillStore() + write all data into the executable. Returns false (and logs) on write failure.
    bool SaveState();
    // Sleeps up to 'seconds' seconds in 100 ms steps, returning early when s_stop is set.
    void SleepSeconds(int seconds) const;

    ClientConfig cfg_;          // start-up configuration (read-only after construction)
    DeviceState state_;         // persistent device data (main thread only)
    std::string server_;        // currently connected server endpoint (empty = searching)
    std::string lastFailed_;    // server that just failed; tried last on the next search
    iot::discovery::ServerLocator locator_;     // finds servers (configured, known, bootstrap, network scan) and tracks known ones
    std::unique_ptr<PluginHost> plugins_;       // loads/runs plugins; created in Run() once the device id is known
    size_t bootstrapCount_ = 0;                 // number of bootstrap entries in use (for the start-up log / config check)
    std::vector<std::string> alarms_;           // active alarms (for change logging)
    EmbeddedStore store_;                       // device data embedded in the executable
    std::vector<std::string> args_;             // command line, for restarts
    bool restartRequested_ = false;             // executable firmware installed - restart into it

    // simulated console (streamed to the manager while a console window is open)
    std::thread consoleThread_;                 // runs ConsoleLoop(); joined in StartConsole() / at the end of Run()
    std::atomic<bool> consoleActive_{ false };  // true while a console session runs; cleared to end it
    std::mutex snapMutex_;                      // guards snap_ (written by main thread, read by console thread)
    Snapshot snap_;                             // latest device data for the console, refreshed by Heartbeat()
    std::chrono::steady_clock::time_point startTime_ = std::chrono::steady_clock::now();   // process start, for "uptime"
    int failures_ = 0;                          // consecutive failed heartbeats; 2 failures trigger a new server search
    int pollInterval_ = 5;                      // seconds between heartbeats, dictated by the server (min 1)
    std::atomic<bool> busy_{ false };           // true during an install/upgrade (raises simulated current; shown in console)
    bool uninstalled_ = false;                  // set by DoUninstall(); makes Run() exit

    static std::atomic<bool> s_stop;            // global stop request (signal handler / RequestStop)
};

// Standard CRC-32 (IEEE 802.3, reflected polynomial 0xEDB88320) of 'data'; used to verify firmware and plugin images.
uint32_t Crc32(const std::string& data);
