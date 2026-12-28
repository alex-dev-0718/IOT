/* event_logger - test plugin: appends a line to <data_dir>/events.log on every poll.
 * Demonstrates host_json parsing and the per-plugin data directory (deleted on "Remove Plugin"). */
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "../../Common/IotPluginApi.h"

static const IotPluginInfo g_info = {
	IOT_PLUGIN_API_VERSION, "event_logger", "1.0.0", "Writes an event log into the plugin data directory"
};

static FILE* g_log;
static char g_path[1024];
static unsigned long g_events;

/* Extracts a JSON string value ("key":"value") with basic escape handling. */
static int json_string(const char* json, const char* key, char* out, size_t out_size)
{
	char pattern[64];
	const char* p;
	size_t n = 0;
	snprintf(pattern, sizeof(pattern), "\"%s\":\"", key);
	p = strstr(json, pattern);
	if (!p) return 0;
	p += strlen(pattern);
	while (*p && *p != '"' && n + 1 < out_size) {
		if (*p == '\\' && p[1]) ++p;   /* \\ -> \ , \" -> " , \/ -> / */
		out[n++] = *p++;
	}
	out[n] = '\0';
	return *p == '"';
}

/* Writes s as a JSON string body (escapes backslashes and quotes). */
static void json_escape(const char* s, char* out, size_t out_size)
{
	size_t n = 0;
	for (; *s && n + 2 < out_size; ++s) {
		if (*s == '\\' || *s == '"') out[n++] = '\\';
		out[n++] = *s;
	}
	out[n] = '\0';
}

IOT_PLUGIN_EXPORT const IotPluginInfo* iot_plugin_info(void) { return &g_info; }

IOT_PLUGIN_EXPORT int iot_plugin_start(const char* host_json)
{
	char dir[900];
	if (!json_string(host_json ? host_json : "", "data_dir", dir, sizeof(dir))) return 1;
#ifdef _WIN32
	snprintf(g_path, sizeof(g_path), "%s\\events.log", dir);
#else
	snprintf(g_path, sizeof(g_path), "%s/events.log", dir);
#endif
	g_log = fopen(g_path, "a");
	if (!g_log) return 2;
	g_events = 0;
	fprintf(g_log, "%ld plugin started\n", (long)time(NULL));
	fflush(g_log);
	return 0;
}

IOT_PLUGIN_EXPORT int iot_plugin_poll(char* out_json, int out_size)
{
	char escaped[2100];
	int n;
	if (!g_log) return -1;
	++g_events;
	fprintf(g_log, "%ld heartbeat event #%lu\n", (long)time(NULL), g_events);
	fflush(g_log);
	json_escape(g_path, escaped, sizeof(escaped));
	n = snprintf(out_json, (size_t)out_size, "{\"events_logged\":%lu,\"log_bytes\":%ld,\"log_file\":\"%s\"}",
				 g_events, ftell(g_log), escaped);
	return (n < 0 || n >= out_size) ? -1 : n;
}

IOT_PLUGIN_EXPORT void iot_plugin_stop(void)
{
	if (g_log) {
		fprintf(g_log, "%ld plugin stopped\n", (long)time(NULL));
		fclose(g_log);
		g_log = NULL;
	}
}
