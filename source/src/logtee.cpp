#define LOGTEE_IMPLEMENTATION
#include "logtee.h"
#include <esp_heap_caps.h>

LogTee LogOut;

static char*    ring = nullptr;
static size_t   cap = 0;
static uint32_t tot = 0;
static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;

static void ensureRing() {
  if (ring) return;
  cap = 48 * 1024;
  ring = (char*)heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
  if (!ring) { cap = 6 * 1024; ring = (char*)malloc(cap); }
  if (!ring) cap = 0;
}
static void put(const uint8_t* b, size_t n) {
  if (!cap) return;
  portENTER_CRITICAL(&mux);
  for (size_t i = 0; i < n; i++) { if (b[i] == '\r') continue; ring[tot % cap] = (char)b[i]; tot++; }
  portEXIT_CRITICAL(&mux);
}

void LogTee::begin(unsigned long baud) { ensureRing(); Serial.setTxBufferSize(1536); Serial.setRxBufferSize(512); Serial.begin(baud);
#ifndef BOARD_VIEWE50
    Serial.setTxTimeoutMs(20);
#endif
}   // native USB
void LogTee::raw(bool on) { rawMode = on; }
size_t LogTee::write(uint8_t c) { if (!rawMode) { ensureRing(); put(&c, 1); } return Serial ? Serial.write(c) : 1; }
size_t LogTee::write(const uint8_t* b, size_t n) {
  if (!rawMode) { ensureRing(); put(b, n); }
  if (!Serial) return n;                                                // no PC on the USB port: never wait for one
  size_t sent = 0; uint32_t stall = 0;                                  // the UART driver may take fewer bytes than offered: keep going until all are out
  while (sent < n) {
    const size_t k = Serial.write(b + sent, n - sent);
    if (k) { sent += k; stall = 0; } else { delay(1); if (++stall > 200) break; }
  }
  return sent;
}
int LogTee::available() { return Serial.available(); }
int LogTee::read() { return Serial.read(); }
int LogTee::peek() { return Serial.peek(); }
void LogTee::flush() { Serial.flush(); }

namespace logtee {
uint32_t total() { return tot; }
size_t capacity() { return cap; }
size_t copySince(uint32_t since, char* out, size_t maxLen, uint32_t* next) {
  if (!cap || !maxLen) { if (next) *next = tot; return 0; }
  portENTER_CRITICAL(&mux);
  uint32_t t = tot;
  uint32_t start = since;
  if (t - start > cap) start = t - cap;                  // the oldest text was overwritten
  if (start > t) start = t;
  size_t n = t - start; if (n > maxLen) n = maxLen;
  for (size_t i = 0; i < n; i++) out[i] = ring[(start + i) % cap];
  portEXIT_CRITICAL(&mux);
  if (next) *next = start + n;
  return n;
}
}
