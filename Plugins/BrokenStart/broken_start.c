/* broken_start - test plugin: valid plugin whose start fails.
 * Installing it must end with status "failed" ("iot_plugin_start returned -5") and nothing left running. */
#include "../../Common/IotPluginApi.h"

static const IotPluginInfo g_info = {
	IOT_PLUGIN_API_VERSION, "broken_start", "1.0.0", "Test plugin: iot_plugin_start always fails"
};

IOT_PLUGIN_EXPORT const IotPluginInfo* iot_plugin_info(void) { return &g_info; }

IOT_PLUGIN_EXPORT int iot_plugin_start(const char* host_json)
{
	(void)host_json;
	return -5;   /* simulated hardware initialisation error */
}
