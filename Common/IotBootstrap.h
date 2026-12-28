// IotBootstrap.h - well-known broadcast servers used for discovery across the internet.
//
// The local network scan cannot reach servers on other networks, so managers and clients also try
// these entries (comma separated) when no preferred or remembered server answers:
//   * full URL           http://65.19.178.51/iot/server.php
//   * host name or IP    iot-broadcast  /  iot.example.com  /  203.0.113.7:8080
//                        (common ports and paths are tried; a DNS name with several A records
//                         reaches several servers - add servers by adding DNS records)
//   * directory URL      https://example.com/iot-servers.json  containing {"servers":["url", ...]}
// After connecting, servers advertise their peers, so one reachable entry is enough.
//
// Override at build time: CMake -DIOT_BOOTSTRAP_SERVERS="url1,host2"  (or a preprocessor definition),
// at run time: client --bootstrap / bootstrap= in client.conf.
#pragma once

#ifndef IOT_BOOTSTRAP_SERVERS
#define IOT_BOOTSTRAP_SERVERS "http://65.19.178.51/iot/server.php,iot-broadcast"
#endif
