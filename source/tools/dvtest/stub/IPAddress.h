#pragma once
#include "Arduino.h"
struct IPAddress {
  uint32_t v = 0;
  IPAddress() {}
  IPAddress(uint8_t a, uint8_t b, uint8_t c, uint8_t d) : v((a << 24) | (b << 16) | (c << 8) | d) {}
  bool fromString(const char* s) { unsigned a, b, c, d; if (sscanf(s, "%u.%u.%u.%u", &a, &b, &c, &d) != 4) return false; v = (a << 24) | (b << 16) | (c << 8) | d; return true; }
  operator bool() const { return v != 0; }
  bool operator==(const IPAddress& o) const { return v == o.v; }
  String toString() const { char b[20]; snprintf(b, sizeof b, "%u.%u.%u.%u", v >> 24, (v >> 16) & 255, (v >> 8) & 255, v & 255); return String(b); }
};
