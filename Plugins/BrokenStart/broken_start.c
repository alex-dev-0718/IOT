/* broken_start - test plugin: valid plugin whose start fails.
 * Installing it must end with status "failed" ("iot_plugin_start returned -5") and nothing left running. */
#include "../../Common/IotPluginApi.h"

/* Static plugin description returned by iot_plugin_info(); valid, so loading succeeds and only start fails. */
static const IotPluginInfo g_info = {
	IOT_PLUGIN_API_VERSION, "broken_start", "1.0.0", "Test plugin: iot_plugin_start always fails"
};

/* Returns the plugin's static info block (never NULL). */
IOT_PLUGIN_EXPORT const IotPluginInfo* iot_plugin_info(void) { return &g_info; }

/* Always fails with -5 to exercise the host's start-failure / rollback path.
 * host_json is ignored. No poll or stop exports: the host must cope with the optional ones missing. */
IOT_PLUGIN_EXPORT int iot_plugin_start(const char* host_json)
{
	(void)host_json;
	return -5;   /* simulated hardware initialisation error */
}
