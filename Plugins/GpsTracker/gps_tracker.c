/* gps_tracker - test plugin: simulated GPS receiver driving a circle around a base position. */
#include <math.h>
#include <stdio.h>
#include <time.h>

#include "../../Common/IotPluginApi.h"

#define PI 3.14159265358979323846

static const IotPluginInfo g_info = {
	IOT_PLUGIN_API_VERSION, "gps_tracker", "1.0.0", "Simulated GPS position, speed and heading"
};

static time_t g_started;

IOT_PLUGIN_EXPORT const IotPluginInfo* iot_plugin_info(void) { return &g_info; }

IOT_PLUGIN_EXPORT int iot_plugin_start(const char* host_json)
{
	(void)host_json;
	g_started = time(NULL);
	return 0;
}

IOT_PLUGIN_EXPORT int iot_plugin_poll(char* out_json, int out_size)
{
	const double base_lat = 37.7749, base_lon = -122.4194;   /* San Francisco */
	const double radius_km = 1.5, period_s = 600.0;           /* one lap every 10 minutes */
	double t = (double)(time(NULL) - g_started);
	double angle = 2.0 * PI * fmod(t, period_s) / period_s;
	double lat = base_lat + (radius_km / 111.32) * sin(angle);
	double lon = base_lon + (radius_km / (111.32 * cos(base_lat * PI / 180.0))) * cos(angle);
	double speed = 2.0 * PI * radius_km / (period_s / 3600.0);  /* km/h */
	double heading = fmod(360.0 - angle * 180.0 / PI, 360.0);
	int satellites = 7 + (int)(t / 20.0) % 5;
	int n = snprintf(out_json, (size_t)out_size,
					 "{\"lat\":%.6f,\"lon\":%.6f,\"speed_kmh\":%.1f,\"heading_deg\":%.0f,\"satellites\":%d}",
					 lat, lon, speed, heading, satellites);
	return (n < 0 || n >= out_size) ? -1 : n;
}

IOT_PLUGIN_EXPORT void iot_plugin_stop(void) {}
