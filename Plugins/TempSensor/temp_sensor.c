/* temp_sensor - sample IOT Client plugin (Windows / Linux / macOS).
 * Simulates a temperature/humidity sensor and reports it as plugin telemetry.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "../../Common/IotPluginApi.h"

/* Static plugin description returned by iot_plugin_info(); must outlive the loaded library,
 * hence static storage. Fields: ABI version, name (matches the manager's plugin name), version,
 * description. */
static const IotPluginInfo g_info = {
	IOT_PLUGIN_API_VERSION,
	"temp_sensor",
	"1.0.0",
	"Simulated temperature / humidity sensor"
};

/* Time of iot_plugin_start(); the simulated readings are a function of the seconds since then. */
static time_t g_started;
/* Number of readings produced (iot_plugin_poll calls) since start; reported as "samples". */
static unsigned long g_samples;

/* Returns the plugin's static info block (never NULL). Called by the host before start. */
IOT_PLUGIN_EXPORT const IotPluginInfo* iot_plugin_info(void)
{
	return &g_info;
}

/* Initialises the simulation: resets the clock origin and sample counter.
 * host_json: host info (device_id, data_dir, platform) - not needed here, ignored.
 * Returns 0 (always succeeds). */
IOT_PLUGIN_EXPORT int iot_plugin_start(const char* host_json)
{
	(void)host_json;
	g_started = time(NULL);
	g_samples = 0;
	return 0;
}

/* Produces one simulated reading as JSON, e.g. {"temperature_c":22.91,"humidity_pct":44.2,"samples":3}.
 * out_json: host buffer of out_size bytes (result is NUL-terminated).
 * Returns the JSON length, or -1 if formatting failed or the buffer is too small (output truncated).
 * Side effect: increments g_samples. */
IOT_PLUGIN_EXPORT int iot_plugin_poll(char* out_json, int out_size)
{
	/* t = seconds since start */
	double t = (double)(time(NULL) - g_started);
	/* 22.5 C baseline, +/-1.8 C slow wave (period 2*pi*60 s, ~6.3 min) plus a small fast ripple as "noise" */
	double temperature = 22.5 + 1.8 * sin(t / 60.0) + 0.1 * sin(t * 1.7);
	/* 45 % baseline, +/-6 % wave with a different period (~9.4 min) so it does not track temperature */
	double humidity = 45.0 + 6.0 * cos(t / 90.0);
	/* n = length snprintf wanted to write (excluding the NUL) */
	int n;
	++g_samples;
	n = snprintf(out_json, (size_t)out_size,
				 "{\"temperature_c\":%.2f,\"humidity_pct\":%.1f,\"samples\":%lu}",
				 temperature, humidity, g_samples);
	return (n < 0 || n >= out_size) ? -1 : n;
}

/* Called before the host unloads the library; nothing to release (no files or threads). */
IOT_PLUGIN_EXPORT void iot_plugin_stop(void)
{
}
