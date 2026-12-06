#pragma once
// MQTT topic helpers — Home Climate System native contract

#include "config.h"
#include <Arduino.h>

// The old + concatenations built 3-4 heap Strings per topic call —
// ~25 topics × 2 s tick = a real realloc cascade on the ESP8266
// (v2 plan #14). One reserved buffer per topic instead.
inline String hcsBase(const String& nodeId) {
  String b;
  b.reserve(sizeof(MQTT_PREFIX) + nodeId.length());
  b += MQTT_PREFIX; b += '/'; b += nodeId;
  return b;
}

inline String hcsTopic(const String& nodeId, const char* leaf) {
  String s;
  s.reserve(sizeof(MQTT_PREFIX) + nodeId.length() + 2 + strlen(leaf));
  s += MQTT_PREFIX; s += '/'; s += nodeId; s += '/'; s += leaf;
  return s;
}

inline String hcsSetTopic(const String& nodeId, const char* leaf) {
  String s;
  s.reserve(sizeof(MQTT_PREFIX) + nodeId.length() + 6 + strlen(leaf));
  s += MQTT_PREFIX; s += '/'; s += nodeId; s += "/set/"; s += leaf;
  return s;
}
