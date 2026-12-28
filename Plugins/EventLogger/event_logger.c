/* event_logger - test plugin: appends a line to <data_dir>/events.log on every poll.
 * Demonstrates host_json parsing and the per-plugin data directory (deleted on "Remove Plugin"). */
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "../../Common/IotPluginApi.h"

/* Static plugin description returned by iot_plugin_info() (ABI version, name, version, description). */
static const IotPluginInfo g_info = {
	IOT_PLUGIN_API_VERSION, "event_logger", "1.0.0", "Writes an event log into the plugin data directory"
};

/* Open log file (append mode) while the plugin is running; NULL before start / after stop. */
static FILE* g_log;
/* Full path of the log file: <data_dir>/events.log. Also reported in the telemetry. */
static char g_path[1024];
/* Number of heartbeat events logged since start. */
static unsigned long g_events;

/* Extracts a JSON string value ("key":"value") with basic escape handling. */
/* json: JSON text to search; key: property name; out/out_size: destination buffer (always
 * NUL-terminated). Minimal parser: expects no whitespace around ':' and decodes only simple
 * backslash escapes (\uXXXX is not decoded). Returns 1 if the complete value was copied, 0 if the
 * key is missing or the value was truncated / unterminated. */
static int json_string(const char* json, const char* key, char* out, size_t out_size)
{
	/* pattern = the text to look for: "key":" */
	char pattern[64];
	/* p = read position in json; n = characters written to out */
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
	/* stopped on the closing quote = success; on NUL or a full buffer = failure */
	return *p == '"';
}

/* Writes s as a JSON string body (escapes backslashes and quotes). */
/* out/out_size: destination buffer, always NUL-terminated; input that does not fit is silently
 * cut off. Needed because Windows paths contain backslashes. Control characters are not escaped. */
static void json_escape(const char* s, char* out, size_t out_size)
{
	/* n = characters written; the loop keeps room for an escape pair plus the NUL */
	size_t n = 0;
	for (; *s && n + 2 < out_size; ++s) {
		if (*s == '\\' || *s == '"') out[n++] = '\\';
		out[n++] = *s;
	}
	out[n] = '\0';
}

/* Returns the plugin's static info block (never NULL). */
IOT_PLUGIN_EXPORT const IotPluginInfo* iot_plugin_info(void) { return &g_info; }

/* Reads data_dir from host_json and opens <data_dir>/events.log for appending (writes a "started" line).
 * Returns 0 on success, 1 if host_json has no usable data_dir, 2 if the log cannot be opened.
 * The host directory is temporary and removed when the plugin is unloaded, so the log is too. */
IOT_PLUGIN_EXPORT int iot_plugin_start(const char* host_json)
{
	/* dir = data_dir from host_json; smaller than g_path so "<dir>/events.log" always fits */
	char dir[900];
	if (!json_string(host_json ? host_json : "", "data_dir", dir, sizeof(dir))) return 1;
	/* use the platform's native path separator */
#ifdef _WIN32
	snprintf(g_path, sizeof(g_path), "%s\\events.log", dir);
#else
	snprintf(g_path, sizeof(g_path), "%s/events.log", dir);
#endif
	g_log = fopen(g_path, "a");
	if (!g_log) return 2;
	g_events = 0;
	/* log lines start with a Unix timestamp; flush so the file is current even if the host crashes */
	fprintf(g_log, "%ld plugin started\n", (long)time(NULL));
	fflush(g_log);
	return 0;
}

/* Appends a "heartbeat event" line to the log and reports JSON
 * {events_logged, log_bytes (current file size via ftell), log_file}.
 * out_json: host buffer of out_size bytes. Returns the JSON length, -1 if not started or it does not fit. */
IOT_PLUGIN_EXPORT int iot_plugin_poll(char* out_json, int out_size)
{
	/* escaped = g_path with JSON escapes; > 2x sizeof(g_path) so even an all-backslash path fits */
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

/* Writes a "stopped" line and closes the log. Safe to call when not started (does nothing). */
IOT_PLUGIN_EXPORT void iot_plugin_stop(void)
{
	if (g_log) {
		fprintf(g_log, "%ld plugin stopped\n", (long)time(NULL));
		fclose(g_log);
		g_log = NULL;
	}
}
