// Minimal Arduino shim so the real P25 / NXDN / M17 firmware files build and run on the PC (tools/dvtest).
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cstdarg>
#include <cctype>
#include <cassert>
#include <string>
#include <strings.h>

uint32_t millis();
inline size_t strlcpy(char* d, const char* s, size_t n) { size_t l = strlen(s); if (n) { size_t c = l >= n ? n - 1 : l; memcpy(d, s, c); d[c] = 0; } return l; }
inline size_t strlcat(char* d, const char* s, size_t n) { size_t dl = strlen(d); if (dl >= n) return n + strlen(s); return dl + strlcpy(d + dl, s, n - dl); }

class String {
  std::string s;
public:
  String() {}
  String(const char* c) : s(c ? c : "") {}
  unsigned length() const { return s.size(); }
  const char* c_str() const { return s.c_str(); }
  void trim() { size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n"); s = a == std::string::npos ? "" : s.substr(a, b - a + 1); }
  int indexOf(char c, int from = 0) const { size_t p = s.find(c, from); return p == std::string::npos ? -1 : (int)p; }
  int lastIndexOf(char c) const { size_t p = s.rfind(c); return p == std::string::npos ? -1 : (int)p; }
  String substring(int a) const { return String(s.substr(a).c_str()); }
  String substring(int a, int b) const { return String(s.substr(a, b - a).c_str()); }
  long toInt() const { return atol(s.c_str()); }
  void toUpperCase() { for (auto& ch : s) ch = toupper((unsigned char)ch); }
  bool startsWith(const char* p) const { return s.rfind(p, 0) == 0; }
  char operator[](int i) const { return s[i]; }
  String& operator+=(const String& o) { s += o.s; return *this; }
  String& operator+=(const char* o) { s += o; return *this; }
  friend String operator+(const String& a, const String& b) { String r; r.s = a.s + b.s; return r; }
};

struct SerialShim {
  void println(const char* c) { ::printf("    log: %s\n", c); }
  int printf(const char* f, ...) { va_list a; va_start(a, f); ::printf("    log: "); int n = vprintf(f, a); va_end(a); return n; }
};
extern SerialShim Serial;
class HardwareSerial {};
