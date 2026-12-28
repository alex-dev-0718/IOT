/* battery_monitor - test plugin: battery that drains to 20 %, then charges back to 100 %.
 * Demonstrates plugin state kept between polls. */
#include <stdio.h>

#include "../../Common/IotPluginApi.h"

static const IotPluginInfo g_info = {
	IOT_PLUGIN_API_VERSION, "battery_monitor", "1.0.0", "Simulated battery level / charging state"
};

static double g_level;
static int g_charging;
static unsigned long g_cycles;

IOT_PLUGIN_EXPORT const IotPluginInfo* iot_plugin_info(void) { return &g_info; }

IOT_PLUGIN_EXPORT int iot_plugin_start(const char* host_json)
{
	(void)host_json;
	g_level = 100.0;
	g_charging = 0;
	g_cycles = 0;
	return 0;
}

IOT_PLUGIN_EXPORT int iot_plugin_poll(char* out_json, int out_size)
{
	double cell_v, temp_c;
	int n;
	if (g_charging) {
		g_level += 4.0;
		if (g_level >= 100.0) { g_level = 100.0; g_charging = 0; ++g_cycles; }
	} else {
		g_level -= 2.5;
		if (g_level <= 20.0) { g_level = 20.0; g_charging = 1; }
	}
	cell_v = 3.3 + 0.9 * (g_level / 100.0);
	temp_c = 25.0 + (g_charging ? 6.0 : 1.5);
	n = snprintf(out_json, (size_t)out_size,
				 "{\"battery_pct\":%.1f,\"charging\":%s,\"cell_v\":%.2f,\"temp_c\":%.1f,\"cycles\":%lu}",
				 g_level, g_charging ? "true" : "false", cell_v, temp_c, g_cycles);
	return (n < 0 || n >= out_size) ? -1 : n;
}

IOT_PLUGIN_EXPORT void iot_plugin_stop(void) {}
