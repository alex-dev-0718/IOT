/* temp_sensor - sample IOT Client plugin (Windows / Linux / macOS).
 * Simulates a temperature/humidity sensor and reports it as plugin telemetry.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "../../Common/IotPluginApi.h"

static const IotPluginInfo g_info = {
	IOT_PLUGIN_API_VERSION,
	"temp_sensor",
	"1.0.0",
	"Simulated temperature / humidity sensor"
};

static time_t g_started;
static unsigned long g_samples;

IOT_PLUGIN_EXPORT const IotPluginInfo* iot_plugin_info(void)
{
	return &g_info;
}

IOT_PLUGIN_EXPORT int iot_plugin_start(const char* host_json)
{
	(void)host_json;
	g_started = time(NULL);
	g_samples = 0;
	return 0;
}

IOT_PLUGIN_EXPORT int iot_plugin_poll(char* out_json, int out_size)
{
	double t = (double)(time(NULL) - g_started);
	double temperature = 22.5 + 1.8 * sin(t / 60.0) + 0.1 * sin(t * 1.7);
	double humidity = 45.0 + 6.0 * cos(t / 90.0);
	int n;
	++g_samples;
	n = snprintf(out_json, (size_t)out_size,
				 "{\"temperature_c\":%.2f,\"humidity_pct\":%.1f,\"samples\":%lu}",
				 temperature, humidity, g_samples);
	return (n < 0 || n >= out_size) ? -1 : n;
}

IOT_PLUGIN_EXPORT void iot_plugin_stop(void)
{
}
