# IOT Solution

| Project | Tech | Purpose |
|---|---|---|
| `IOT Manager` | MFC dialog (Windows) | Monitor devices, set tags, upgrade firmware (with progress), install/remove plugins, uninstall, keep a local SQLite copy |
| `IOT Client` | C++17, CMake + `.vcxproj` (Windows / Linux / macOS) | Simulated IoT device, hosts plugins |
| `IOT Server/server.php` | One pure PHP file + MySQL | Broadcast server relaying manager ⇄ client traffic |
| `Plugins/TempSensor` | C shared library | Sample plugin (`temp_sensor`) |
| `Common` | Shared headers | `MiniJson.h` (JSON), `IotHttp.*` (HTTP/HTTPS), `IotDiscovery.*`, `IotPluginApi.h` (plugin ABI) |

All traffic is HTTP or HTTPS. Clients poll the server (heartbeats). The manager polls every 2 s.

## Local testing (XAMPP on this machine)
```powershell
cd D:\IOT\IOT\TestEnv
.\Setup-TestEnv.ps1          # one time: MySQL db/user 'iot', publishes C:\xampp\htdocs\iot -> IOT Server, test firmware
# build the solution: Debug | x64
.\Start-TestEnv.ps1          # server 2 on :8081, 3 simulated devices, IOT Manager (-Devices N, -Configuration Release)
.\Stop-TestEnv.ps1           # stop devices/manager/server 2  (-ResetData wipes server tables + device states)
```
Servers: `http://localhost/iot/server.php`, `https://localhost/iot/server.php` (self-signed, so tick *Accept self-signed*) and `http://127.0.0.1:8081/server.php`.
Test firmware images: `TestEnv\firmware\firmware_2.0.0.bin`, `firmware_3.0.0.bin`.

## Broadcast server
1. Create a MySQL database and user, e.g. `CREATE DATABASE iot; CREATE USER 'iot'@'%' IDENTIFIED BY '...'; GRANT ALL ON iot.* TO 'iot'@'%';`
2. Edit the constants at the top of `server.php` (or set the `IOT_*` environment variables): DB credentials, `MANAGER_KEY`, `DEVICE_KEY`.
3. Copy `server.php` to any PHP 7.4+/8.x web server with `pdo_mysql` (Apache, Nginx, IIS, or `php -S 0.0.0.0:8080`). Use HTTPS in production.
4. Tables are created automatically on the first `?action=ping`.

**Several servers:** deploy the same file on as many hosts as you like, all pointing at the same MySQL database. A device on server A and a manager on server B still see each other.

The server stores firmware and plugin packages in 512 KB pieces, so `max_allowed_packet` doesn't limit their size. Only PHP's `post_max_size` matters, and the package limit is 32 MB.

**Keeping the database small:** once every targeted device has finished downloading a package, its bytes are deleted automatically. Only the metadata row is kept (`purged_at`). Each upload also sweeps abandoned packages older than 10 minutes. The manager uploads a fresh copy for every install or upgrade, so nothing needs the old bytes again. InnoDB reuses the freed space; to shrink the files on disk, run `OPTIMIZE TABLE package_chunks` occasionally.

## Automatic discovery (no configuration needed)
The manager and the clients find a broadcast server automatically and connect to it. Everything happens over HTTP/HTTPS (`Common/IotDiscovery.*`). They try candidates in this order:
1. **Preferred URLs** (optional): the manager's server box, or the client's `servers=` / `--server`.
2. **Known servers**: the last working server, plus *peers*. Every server's `ping` lists the other servers that share its database. The manager keeps known servers in its local DB, the client in its embedded data.
3. **Internet bootstrap** (servers on other networks, which a scan can't reach): the well-known entries in [Common/IotBootstrap.h](Common/IotBootstrap.h). Each entry can be:
   - a server URL
   - a host name or IP: common ports and paths are tried. A DNS name with several A records reaches several servers, so adding a server is just adding a DNS record.
   - the URL of a JSON directory file `{"servers":[...]}` hosted anywhere

   To change the list:
   - at build time: edit the header, or use CMake `-DIOT_BOOTSTRAP_SERVERS="..."`
   - for one client: `--bootstrap <list>`, `--no-bootstrap`, or `bootstrap=` in `client.conf`

   One reachable entry is enough, because servers then advertise their peers.
4. **Network scan**: this machine and its private LAN /24 subnets (10.x, 172.16-31.x, 192.168.x). Ports are `80, 8080, 8081, 443` and paths are `/iot/server.php, /server.php`. A fast TCP probe runs first, then `?action=ping` checks each candidate. Public adapter addresses are probed only on the machine's own IP. A scan takes about 1-3 s and runs at most every 30 s.

If the current server stops answering, the search starts again, beginning with the other known servers (failover).
Client options: `--no-scan`, `--local-scan-only`, `scan_ports=`, `scan_paths=`.
In production, use HTTPS with trusted certificates, because any host that answers `ping` correctly is accepted.

## Client
```
# Windows: build "IOT Client" in the solution, or use CMake
# Linux/macOS (OpenSSL dev package enables https://):
cmake -S . -B build && cmake --build build
./build/IOT\ Client/iot_client --server http://192.168.1.10/server.php --key CHANGE_ME_DEVICE_KEY --tag "Lab"
```
Options can also come from an optional `client.conf` that you create yourself (see `client.conf.example`); the client never creates it.

### One executable = one device (no data files)
The client is a *simulated* device, so it keeps **all** its data inside its own executable, like a device's flash memory. That data is its identity, tag, firmware version and images, parameters, known servers and plugins. It is stored in a data block appended to the program (`EmbeddedStore`), and the client writes no data files next to itself.
- **More devices:** each copy of the executable is a separate device. Use `iot_client --clone <file>` to write a fresh copy without data. Starting the same executable twice is refused.
- `--info` shows the embedded data, and `--factory-reset` erases it. **Uninstall** from the manager also erases it and leaves the bare program.
- `--import-state <file>` migrates a device from an older version (state file + `.plugins` folder + `.firmware.bin`) into the executable, then deletes those files.
- **How the executable is rewritten** depends on the platform:
  - Windows: the running image can't be overwritten, but it can be renamed. The new file takes its place, and the hidden `iot_client.exe.old~<pid>` is deleted when the process exits, or on the next start after a crash.
  - Linux/macOS: the new file is written next to it and atomically renamed over it.
- **Plugins** run from memory. On Linux they use an anonymous `memfd` and never touch the disk. On macOS a temp file is unlinked right after loading. On Windows a hidden temporary copy in `%TEMP%` exists only while the plugin is loaded. Each plugin's scratch `data_dir` is a temp folder that is removed when the plugin unloads.
Networking uses only OS facilities: sockets for `http://`, WinHTTP (Windows) or OpenSSL (Linux/macOS) for `https://`.

**macOS** (written for macOS but not yet compiled or tested on a Mac): you need Xcode command line tools and CMake. For `https://`, also install `brew install openssl@3`; CMake finds Homebrew's OpenSSL automatically, and without it the client supports `http://` only. The minimum macOS version is 10.15. For plugins that run on both Apple Silicon and Intel, build with `-DCMAKE_OSX_ARCHITECTURES="arm64;x86_64"`. The manager detects such files as `macos-universal`.

## Firmware parameters (limits and alarms)
In the **Upgrade Firmware** dialog you can also set **firmware parameters**: *Low voltage limit (V)* and *Low current limit (A)*. Leave a field empty to keep the device's current value.
- The parameters travel with the upgrade command. The device applies them **only after the firmware installed successfully**, and keeps them in its embedded data.
- The device checks every sensor reading against its limits:
  - When a limit is crossed, it raises `LOW_VOLTAGE` / `LOW_CURRENT` (and `HIGH_VOLTAGE` / `HIGH_CURRENT` if the `high_*_limit` keys are set), logs `ALARM ...`, and logs `alarm cleared ...` when the reading recovers.
  - Active alarms are reported in every heartbeat.
- The manager shows the **Parameters** and **Alarms** columns. In the device console, `params` lists the parameters, and `status` / `sensors` show the limits and alarms.
- The API is generic: `upgrade` accepts `params` as an object of up to 16 entries, with lower-case keys and number or short text values. That makes adding more parameters easy.

## Device console
In the manager, select one device and click **Console...** to open that device's **simulated console**. It is not a shell on the host OS. Besides the commands below, `flash` shows the firmware banks and upgrade methods.
- The window shows the device's console output: recent history first, then live lines as the device prints them.
- You can type the device's built-in commands: `help`, `status`, `sensors`, `plugins`, `net`, `uptime`, `log [n]`, `version` and `echo`. `clear` clears the window, and the Up/Down keys browse your command history.
- The device joins within one heartbeat interval (about 5 s). After that, a command takes well under a second to come back.
- The session ends 60 s after the console window is closed. Console lines are deleted from the server after an hour.

## Manager
Enter the server URLs (one per line) and the manager key, then click **Find Server & Connect**.
- **Upgrade Firmware...** opens the upgrade dialog. The selected devices are grouped by platform, because each platform reports its own **upgrade methods**. For each platform group you choose a method and a firmware file; the version and firmware parameters are set once for all groups. Every device downloads its file, verifies the CRC32 and installs it with the chosen method. The progress appears in the list and in the progress bar.

  | Method | Platforms | What the device does |
  |---|---|---|
  | `flash` | all | Writes the image over the active bank of its embedded flash |
  | `ab` | all | Writes the inactive bank, re-reads it from the executable and checks the CRC (self-test), then switches. The previous image stays in the other bank |
  | `exe-swap` | Windows | The file must be an `iot_client.exe` for the device's platform. The device swaps its program (rename the running image, put the new one in place), keeps its data, and starts again in the same console |
  | `exec-replace` | Linux, macOS | The file must be an `iot_client` executable for the device's platform. The device atomically replaces its program, keeps its data, and `exec`s into it (same PID) |

  The dialog rejects an executable built for the wrong platform, and so does the device if one is pushed through the API. With the executable methods, the device reports *restarting* and then *installed* once the new program is running. The console command `flash` shows the banks and the methods a device supports.
- **Uninstall**: the device removes its software and reports *uninstalled*.
- **Save / Load Local DB**: device information is stored in `%LOCALAPPDATA%\IOTManager\iotmanager.db`. It uses the Windows built-in `winsqlite3`, so no extra DLLs are needed. The settings are stored there too, and the key is encrypted with DPAPI.

## Plugins
A plugin is a native shared library (`.dll` / `.so` / `.dylib`) that implements the small C interface in [Common/IotPluginApi.h](Common/IotPluginApi.h). It exports these functions:
- `iot_plugin_info` (required)
- `iot_plugin_start` (required)
- `iot_plugin_poll` (optional): returns a JSON object of telemetry
- `iot_plugin_stop` (optional)

To install a plugin:
1. Build the plugin for the target platform. `Plugins/TempSensor` is a sample: it builds with the solution, or with CMake on Linux/macOS.
2. In the manager, select the devices, enter a **Plugin version** and click **Install Plugin...**. The file name (without extension) becomes the plugin name. The manager reads the binary header to detect the target platform (`windows-x64`, `linux-arm64`, `macos-universal`, ...).
3. Each device downloads the plugin in chunks, checks it with CRC32, makes sure it matches its platform, then loads and starts it.
   - Progress appears in the **Plugins** column and the progress bar.
   - A device on a different platform rejects the build with a clear message.
   - When upgrading, the old version keeps running if the new one fails to start.
4. Installed plugins are reloaded when the client restarts. Their telemetry is sent with every heartbeat and shown in the **Plugins** column.
5. **Remove Plugin** stops and unloads the plugin selected in the combo box, then deletes its files from the selected devices.

### Test plugins (`Plugins/`, built into `x64\<Config>\plugins\` or `<Config>\plugins\` for x86)
| Plugin | What it tests |
|---|---|
| `temp_sensor` | Basic telemetry (temperature / humidity) |
| `gps_tracker` | Moving position, speed, heading, satellites |
| `battery_monitor` | State kept between polls (drains to 20 %, charges to 100 %) |
| `event_logger` | Parses `host_json`, writes `events.log` in its private `data_dir`. **Remove Plugin** deletes the folder |
| `broken_start` | `iot_plugin_start` fails, so the device reports **failed** and nothing stays installed |
| `not_a_plugin` | Ordinary DLL without plugin exports. The manager **rejects** it, and so does the device if it's pushed through the API |

All plugin projects share `Plugins/IotPlugin.props` (Windows) and `Plugins/CMakeLists.txt` (`iot_add_plugin(name source.c)`, Linux/macOS). To add a new plugin, copy one of the folders.

Security note: plugins are native code that runs inside the client. Only the holder of the manager key can push them. In production, use HTTPS (and consider signing plugins).

## HTTP API (`server.php?action=...`, header `X-Api-Key`)
- `ping` needs no key.
- Device actions: `heartbeat`, `fw_chunk`, `plugin_chunk`, `progress`.
- Manager actions: `devices`, `firmwares`, `upload_firmware`, `upgrade`, `uninstall`, `plugins`, `upload_plugin`, `install_plugin`, `remove_plugin`, `set_tag`, `delete_device`.
