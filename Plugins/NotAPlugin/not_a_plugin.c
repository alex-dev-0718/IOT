/* not_a_plugin - test file: an ordinary shared library WITHOUT the IOT plugin exports.
 * The manager must refuse to install it ("does not export iot_plugin_info / iot_plugin_start"). */
#if defined(_WIN32)
#define EXPORT __declspec(dllexport)
#else
#define EXPORT __attribute__((visibility("default")))
#endif

EXPORT int add_numbers(int a, int b)
{
	return a + b;
}
