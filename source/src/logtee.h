// Tee for the USB serial port: everything the firmware prints with Serial.print/printf also goes into a ring buffer in PSRAM, which the
// browser UI shows as a live log. Project source files include this header LAST (after all other includes): it renames Serial to LogOut
// from that point on. Input (commands typed on the USB port) is passed through to the real serial port unchanged.
#pragma once
#include <Arduino.h>

class LogTee : public Stream {
 public:
  void begin(unsigned long baud);
  void raw(bool on);                                   // binary output (the screenshot stream): sent to the port but not logged
  size_t write(uint8_t c) override;
  size_t write(const uint8_t* b, size_t n) override;
  using Print::write;
  int available() override;
  int read() override;
  int peek() override;
  void flush() override;
 private:
  bool rawMode = false;
};
extern LogTee LogOut;

namespace logtee {
uint32_t total();                                      // bytes logged since boot
size_t copySince(uint32_t since, char* out, size_t maxLen, uint32_t* next);   // text from byte position `since` (oldest kept if too old)
size_t capacity();
}

#ifndef LOGTEE_IMPLEMENTATION
#define Serial LogOut
#endif
