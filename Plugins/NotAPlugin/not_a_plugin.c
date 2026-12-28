/* not_a_plugin - test file: an ordinary shared library WITHOUT the IOT plugin exports.
 * The manager must refuse to install it ("does not export iot_plugin_info / iot_plugin_start"). */
/* EXPORT: makes add_numbers visible outside the library (same idea as IOT_PLUGIN_EXPORT), so the
 * file builds a real shared library with an export - just not the ones the host looks for. */
#if defined(_WIN32)
#define EXPORT __declspec(dllexport)
#else
#define EXPORT __attribute__((visibility("default")))
#endif

/* Dummy export: returns a + b. Exists only so the library is not empty; never called by the host. */
EXPORT int add_numbers(int a, int b)
{
	return a + b;
}
