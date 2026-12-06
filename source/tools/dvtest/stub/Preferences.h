#pragma once
#include "Arduino.h"
class Preferences {
public:
  void begin(const char*, bool = false) {}
  void end() {}
  void putString(const char*, const String&) {}
  void putString(const char*, const char*) {}
  String getString(const char*, const char* d = "") { return String(d); }
  void putBool(const char*, bool) {}
  bool getBool(const char*, bool d = false) { return d; }
};
