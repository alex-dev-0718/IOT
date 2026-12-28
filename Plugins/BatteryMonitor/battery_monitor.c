/* battery_monitor - test plugin: battery that drains to 20 %, then charges back to 100 %.
 * Demonstrates plugin state kept between polls. */
#include <stdio.h>

#include "../../Common/IotPluginApi.h"

/* Static plugin description returned by iot_plugin_info() (ABI version, name, version, description). */
static const IotPluginInfo g_info = {
	IOT_PLUGIN_API_VERSION, "battery_monitor", "1.0.0", "Simulated battery level / charging state"
};

/* Simulated state of charge in percent (20..100); changes by one step per poll. */
static double g_level;
/* 1 while charging (level rising), 0 while discharging. */
static int g_charging;
/* Completed charge cycles: incremented each time the battery reaches 100 % while charging. */
static unsigned long g_cycles;

/* Returns the plugin's static info block (never NULL). */
IOT_PLUGIN_EXPORT const IotPluginInfo* iot_plugin_info(void) { return &g_info; }

/* Resets the simulation to a full, discharging battery with 0 cycles. host_json is ignored.
 * Returns 0 (always succeeds). State is not persisted: a restart begins at 100 % again. */
IOT_PLUGIN_EXPORT int iot_plugin_start(const char* host_json)
{
	(void)host_json;
	g_level = 100.0;
	g_charging = 0;
	g_cycles = 0;
	return 0;
}

/* Advances the simulation by one step and writes it as JSON
 * (battery_pct, charging, cell_v, temp_c, cycles). The step is per poll, not per second, so the
 * speed depends on the host's heartbeat interval.
 * out_json: host buffer of out_size bytes. Returns the JSON length, or -1 if it does not fit. */
IOT_PLUGIN_EXPORT int iot_plugin_poll(char* out_json, int out_size)
{
	/* derived values: cell voltage and battery temperature; n = JSON length */
	double cell_v, temp_c;
	int n;
	/* charge +4 % per poll up to 100 %, discharge -2.5 % per poll down to 20 %, then switch direction */
	if (g_charging) {
		g_level += 4.0;
		if (g_level >= 100.0) { g_level = 100.0; g_charging = 0; ++g_cycles; }
	} else {
		g_level -= 2.5;
		if (g_level <= 20.0) { g_level = 20.0; g_charging = 1; }
	}
	/* Li-ion style voltage: linear map 0..100 % -> 3.3..4.2 V (so 20 % ~ 3.48 V) */
	cell_v = 3.3 + 0.9 * (g_level / 100.0);
	/* the battery runs warmer while charging */
	temp_c = 25.0 + (g_charging ? 6.0 : 1.5);
	n = snprintf(out_json, (size_t)out_size,
				 "{\"battery_pct\":%.1f,\"charging\":%s,\"cell_v\":%.2f,\"temp_c\":%.1f,\"cycles\":%lu}",
				 g_level, g_charging ? "true" : "false", cell_v, temp_c, g_cycles);
	return (n < 0 || n >= out_size) ? -1 : n;
}

/* Nothing to release before unloading. */
IOT_PLUGIN_EXPORT void iot_plugin_stop(void) {}
