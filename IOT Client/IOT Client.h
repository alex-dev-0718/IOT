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

struct ClientConfig {
    std::vector<std::string> servers;            // optional: preferred server endpoints, tried first
    bool autoScan = true;                        // scan this machine / local network when nothing else answers
    bool scanSubnet = true;                      // false: auto scan only this machine
    std::vector<int> scanPorts;                  // empty = defaults (80, 8080, 8081, 443)
    std::vector<std::string> scanPaths;          // empty = defaults (/iot/server.php, /server.php)
    bool bootstrapOverride = false;              // true: use 'bootstrap' instead of the built-in list
    std::vector<std::string> bootstrap;          // internet rendezvous entries (see IotBootstrap.h)
    std::string deviceKey = "CHANGE_ME_DEVICE_KEY";
    std::string importState;                     // old-style state file to migrate into the executable
    std::string tag;                              // initial tag (manager may override it)
    std::string firmware = "1.0.0";               // firmware version reported on first start
    bool insecureTls = false;
    int timeoutMs = 8000;
};

struct DeviceState {
    std::string deviceId;
    std::string tag;
    std::string firmware;
    std::vector<std::string> knownServers;   // discovered servers, remembered across restarts
    std::vector<PluginRecord> plugins;       // installed plugins, reloaded at startup
    std::string paramsJson = "{}";          // firmware parameters (e.g. low_voltage_limit), set by upgrades
};

class IotDevice {
public:
    // Thread-safe copy of the device state used by the console thread.
    struct Snapshot {
        std::string server, deviceId, tag, firmware, localIp, pluginsJson, paramsJson, flashJson;
        size_t embeddedBytes = 0;
        std::vector<std::string> knownServers, alarms;
        double voltage = 0.0, current = 0.0;
    };

    IotDevice(ClientConfig cfg, std::vector<std::string> args);
    int Run();
    static void RequestStop() { s_stop = true; }

private:
    bool Discover();
    bool Heartbeat();
    bool Api(const std::string& method, const std::string& action, const std::string& query,
             const std::string& body, mj::Value* json, std::string* raw = nullptr);
    void HandleCommand(const mj::Value& cmd);
    void DoUpgrade(long long commandId, const mj::Value& fw, const mj::Value& params, std::string method);
    static mj::Value UpgradeMethods();        // platform-dependent firmware upgrade methods
    bool ImportState(const std::string& file, std::string& err);
    void FillStore();
    std::vector<std::string> EvaluateAlarms(double voltage, double current);
    void DoUninstall(long long commandId);
    void DoInstallPlugin(long long commandId, const mj::Value& plugin);
    void DoRemovePlugin(long long commandId, const std::string& name);
    bool Download(const std::string& action, long long id, long long size, std::string& image,
                  const std::function<void(int percent, size_t bytes)>& onProgress);
    void ReportProgress(long long commandId, const std::string& stage, int percent,
                        const std::string& message, const std::string& firmware = std::string());
    void ReportPluginProgress(long long commandId, const std::string& plugin, const std::string& version,
                              const std::string& stage, int percent, const std::string& message);
    void SendProgress(const mj::Value& body);
    void StartConsole();
    void ConsoleLoop();
    std::vector<std::string> ConsoleCommand(const std::string& line, const Snapshot& s);
    void SampleSensors(double& voltage, double& current) const;
    bool LoadState();
    bool SaveState();
    void SleepSeconds(int seconds) const;

    ClientConfig cfg_;
    DeviceState state_;
    std::string server_;        // currently connected server endpoint (empty = searching)
    std::string lastFailed_;    // server that just failed; tried last on the next search
    iot::discovery::ServerLocator locator_;
    std::unique_ptr<PluginHost> plugins_;
    size_t bootstrapCount_ = 0;
    std::vector<std::string> alarms_;           // active alarms (for change logging)
    EmbeddedStore store_;                       // device data embedded in the executable
    std::vector<std::string> args_;             // command line, for restarts
    bool restartRequested_ = false;             // executable firmware installed - restart into it

    // simulated console (streamed to the manager while a console window is open)
    std::thread consoleThread_;
    std::atomic<bool> consoleActive_{ false };
    std::mutex snapMutex_;
    Snapshot snap_;
    std::chrono::steady_clock::time_point startTime_ = std::chrono::steady_clock::now();
    int failures_ = 0;
    int pollInterval_ = 5;
    std::atomic<bool> busy_{ false };
    bool uninstalled_ = false;

    static std::atomic<bool> s_stop;
};

uint32_t Crc32(const std::string& data);
