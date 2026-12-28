# IOT Client : cross-platform IoT device simulator (Windows / Linux / macOS).
#
# Networking uses only OS-provided facilities:
#   http://  -> Winsock / BSD sockets
#   https:// -> WinHTTP on Windows, OpenSSL on Linux/macOS (enabled automatically when found)

add_executable (iot_client
  "IOT Client.cpp"
  "IOT Client.h"
  "PluginHost.cpp"
  "PluginHost.h"
  "EmbeddedStore.cpp"
  "EmbeddedStore.h"
  "../Common/IotBinary.h"
  "../Common/IotPluginApi.h"
  "../Common/IotHttp.cpp"
  "../Common/IotHttp.h"
  "../Common/IotDiscovery.cpp"
  "../Common/IotDiscovery.h"
  "../Common/IotBootstrap.h"
  "../Common/MiniJson.h")

target_compile_features(iot_client PRIVATE cxx_std_17)

# Internet bootstrap servers built into the client (see Common/IotBootstrap.h for the default).
set(IOT_BOOTSTRAP_SERVERS "" CACHE STRING "Comma separated bootstrap URLs / host names (empty = built-in default)")
if (IOT_BOOTSTRAP_SERVERS)
  target_compile_definitions(iot_client PRIVATE "IOT_BOOTSTRAP_SERVERS=\"${IOT_BOOTSTRAP_SERVERS}\"")
endif()
set_target_properties(iot_client PROPERTIES CXX_EXTENSIONS OFF)

if (WIN32)
  target_link_libraries(iot_client PRIVATE ws2_32 winhttp iphlpapi)
  target_compile_definitions(iot_client PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  option(IOT_CLIENT_USE_OPENSSL "Enable https:// on Linux/macOS via OpenSSL" ON)
  if (IOT_CLIENT_USE_OPENSSL)
    # macOS does not ship OpenSSL headers; look in the Homebrew prefixes (Apple Silicon and Intel)
    if (APPLE AND NOT OPENSSL_ROOT_DIR)
      foreach (prefix /opt/homebrew/opt/openssl@3 /usr/local/opt/openssl@3 /opt/homebrew/opt/openssl /usr/local/opt/openssl)
        if (EXISTS "${prefix}/include/openssl/ssl.h")
          set(OPENSSL_ROOT_DIR "${prefix}")
          break()
        endif()
      endforeach()
    endif()
    find_package(OpenSSL QUIET)
    if (OpenSSL_FOUND)
      target_compile_definitions(iot_client PRIVATE IOT_HAVE_OPENSSL)
      target_link_libraries(iot_client PRIVATE OpenSSL::SSL OpenSSL::Crypto)
    else()
      message(WARNING "OpenSSL not found: iot_client will support http:// only")
    endif()
  endif()
  find_package(Threads REQUIRED)
  target_link_libraries(iot_client PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
endif()

# The client keeps all device data inside its executable; no config/data files are created.
# client.conf.example documents an optional config file you can create yourself.

install(TARGETS iot_client RUNTIME DESTINATION bin)
