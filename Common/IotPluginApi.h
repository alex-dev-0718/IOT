/* IotPluginApi.h - C ABI between the IOT Client (host) and dynamically installed plugins.
 *
 * A plugin is a shared library (.dll / .so / .dylib) built for the device platform that exports:
 *
 *   const IotPluginInfo* iot_plugin_info(void);              required
 *   int  iot_plugin_start(const char* host_json);            required, 0 = success
 *   int  iot_plugin_poll(char* out_json, int out_size);      optional, writes a JSON object with
 *                                                            telemetry, returns length (<0 = error)
 *   void iot_plugin_stop(void);                              optional
 *
 * host_json example: {"device_id":"DEV-1234","data_dir":"/path/for/plugin/files","platform":"linux-x64"}
 * All strings are UTF-8. Functions are called from the client's main thread only.
 */
#ifndef IOT_PLUGIN_API_H
#define IOT_PLUGIN_API_H

/* Version of this ABI. Bump when the exported function set or IotPluginInfo layout changes; the host
 * rejects plugins whose IotPluginInfo::api_version differs. */
#define IOT_PLUGIN_API_VERSION 1

/* IOT_PLUGIN_EXPORT: put in front of each exported plugin function so the symbol is visible to the host
 * (dllexport on Windows, default ELF/Mach-O visibility elsewhere, which matters with -fvisibility=hidden).
 * Combine with extern "C" in C++ plugins to avoid name mangling. */
#if defined(_WIN32)
#define IOT_PLUGIN_EXPORT __declspec(dllexport)
#else
#define IOT_PLUGIN_EXPORT __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Static description returned by iot_plugin_info(). The plugin owns the struct and its strings; they must
 * stay valid (typically static storage) for as long as the library is loaded. */
typedef struct IotPluginInfo {
	int api_version;          /* must be IOT_PLUGIN_API_VERSION */
	const char* name;         /* should match the plugin name used by the manager */
	const char* version;      /* free-form plugin version string, e.g. "1.2.0" (UTF-8) */
	const char* description;  /* short human-readable description shown to users (UTF-8) */
} IotPluginInfo;

/* Function-pointer types the host uses after looking up the exports by name (GetProcAddress / dlsym). */

/* iot_plugin_info: returns the plugin's static info block; must not be NULL. Called before start. */
typedef const IotPluginInfo* (*iot_plugin_info_fn)(void);
/* iot_plugin_start: initialise the plugin. host_json = UTF-8 JSON object with device_id, data_dir and
 * platform (see example above). Return 0 on success, any other value aborts loading the plugin. */
typedef int (*iot_plugin_start_fn)(const char* host_json);
/* iot_plugin_poll: called periodically. Write a NUL-terminated JSON object (telemetry) into out_json,
 * which has room for out_size bytes. Return the number of bytes written (0 = nothing), <0 on error. */
typedef int (*iot_plugin_poll_fn)(char* out_json, int out_size);
/* iot_plugin_stop: release resources before the host unloads the library. */
typedef void (*iot_plugin_stop_fn)(void);

#ifdef __cplusplus
}
#endif

#endif /* IOT_PLUGIN_API_H */
