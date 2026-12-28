/* gps_tracker - test plugin: simulated GPS receiver driving a circle around a base position. */
#include <math.h>
#include <stdio.h>
#include <time.h>

#include "../../Common/IotPluginApi.h"

/* Pi, defined locally because M_PI is not standard C (missing on MSVC without _USE_MATH_DEFINES). */
#define PI 3.14159265358979323846

/* Static plugin description returned by iot_plugin_info() (ABI version, name, version, description). */
static const IotPluginInfo g_info = {
	IOT_PLUGIN_API_VERSION, "gps_tracker", "1.0.0", "Simulated GPS position, speed and heading"
};

/* Time of iot_plugin_start(); the position on the circle is derived from the seconds since then. */
static time_t g_started;

/* Returns the plugin's static info block (never NULL). */
IOT_PLUGIN_EXPORT const IotPluginInfo* iot_plugin_info(void) { return &g_info; }

/* Starts the simulated drive at angle 0 (due east of the base). host_json is ignored.
 * Returns 0 (always succeeds). */
IOT_PLUGIN_EXPORT int iot_plugin_start(const char* host_json)
{
	(void)host_json;
	g_started = time(NULL);
	return 0;
}

/* Writes the current simulated fix as JSON (lat, lon, speed_kmh, heading_deg, satellites).
 * out_json: host buffer of out_size bytes. Returns the JSON length, or -1 if it does not fit. */
IOT_PLUGIN_EXPORT int iot_plugin_poll(char* out_json, int out_size)
{
	const double base_lat = 37.7749, base_lon = -122.4194;   /* San Francisco */
	const double radius_km = 1.5, period_s = 600.0;           /* one lap every 10 minutes */
	/* t = seconds since start */
	double t = (double)(time(NULL) - g_started);
	/* angle = position on the circle in radians (0..2*pi), counter-clockwise from east */
	double angle = 2.0 * PI * fmod(t, period_s) / period_s;
	/* convert km to degrees: 1 deg latitude ~ 111.32 km; 1 deg longitude shrinks by cos(latitude) */
	double lat = base_lat + (radius_km / 111.32) * sin(angle);
	double lon = base_lon + (radius_km / (111.32 * cos(base_lat * PI / 180.0))) * cos(angle);
	/* constant speed = circumference / lap time in hours (~56.5 km/h) */
	double speed = 2.0 * PI * radius_km / (period_s / 3600.0);  /* km/h */
	/* compass heading of the tangent when moving counter-clockwise (0 = north, 90 = east) */
	double heading = fmod(360.0 - angle * 180.0 / PI, 360.0);
	/* fake satellite count cycling through 7..11, changing every 20 s */
	int satellites = 7 + (int)(t / 20.0) % 5;
	/* n = length snprintf wanted to write (excluding the NUL) */
	int n = snprintf(out_json, (size_t)out_size,
					 "{\"lat\":%.6f,\"lon\":%.6f,\"speed_kmh\":%.1f,\"heading_deg\":%.0f,\"satellites\":%d}",
					 lat, lon, speed, heading, satellites);
	return (n < 0 || n >= out_size) ? -1 : n;
}

/* Nothing to release before unloading. */
IOT_PLUGIN_EXPORT void iot_plugin_stop(void) {}
