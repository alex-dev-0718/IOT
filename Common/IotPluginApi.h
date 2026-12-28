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

#define IOT_PLUGIN_API_VERSION 1

#if defined(_WIN32)
#define IOT_PLUGIN_EXPORT __declspec(dllexport)
#else
#define IOT_PLUGIN_EXPORT __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct IotPluginInfo {
	int api_version;          /* must be IOT_PLUGIN_API_VERSION */
	const char* name;         /* should match the plugin name used by the manager */
	const char* version;
	const char* description;
} IotPluginInfo;

typedef const IotPluginInfo* (*iot_plugin_info_fn)(void);
typedef int (*iot_plugin_start_fn)(const char* host_json);
typedef int (*iot_plugin_poll_fn)(char* out_json, int out_size);
typedef void (*iot_plugin_stop_fn)(void);

#ifdef __cplusplus
}
#endif

#endif /* IOT_PLUGIN_API_H */
