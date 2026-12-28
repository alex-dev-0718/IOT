# IOT Client plugins (shared libraries loaded at runtime by iot_client).
# Output: <build dir>/plugins/<name>.dll | .so | .dylib

set(IOT_PLUGIN_OUTPUT_DIR "${CMAKE_BINARY_DIR}/plugins")

function(iot_add_plugin name)
  add_library(${name} SHARED ${ARGN} "${CMAKE_CURRENT_SOURCE_DIR}/../Common/IotPluginApi.h")
  set_target_properties(${name} PROPERTIES
	PREFIX ""                                   # gps_tracker.so, not libgps_tracker.so
	C_VISIBILITY_PRESET hidden                  # only IOT_PLUGIN_EXPORT symbols are exported
	LIBRARY_OUTPUT_DIRECTORY "${IOT_PLUGIN_OUTPUT_DIR}"
	RUNTIME_OUTPUT_DIRECTORY "${IOT_PLUGIN_OUTPUT_DIR}")
  if (MSVC)
	set_property(TARGET ${name} PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	target_compile_definitions(${name} PRIVATE _CRT_SECURE_NO_WARNINGS)
  else()
	target_link_libraries(${name} PRIVATE m)
  endif()
endfunction()

iot_add_plugin(temp_sensor     TempSensor/temp_sensor.c)
iot_add_plugin(gps_tracker     GpsTracker/gps_tracker.c)
iot_add_plugin(battery_monitor BatteryMonitor/battery_monitor.c)
iot_add_plugin(event_logger    EventLogger/event_logger.c)
iot_add_plugin(broken_start    BrokenStart/broken_start.c)   # test: start fails -> device reports "failed"
iot_add_plugin(not_a_plugin    NotAPlugin/not_a_plugin.c)    # test: manager rejects it (no plugin exports)
set_target_properties(not_a_plugin PROPERTIES C_VISIBILITY_PRESET default)
