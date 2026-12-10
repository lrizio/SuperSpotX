// Call history that survives restarts: every call (over the air, from a reflector or from the DMR network) is appended to a ring in the unused
// tail of the big data partition (the last 128 KB of "dmrdb"; the DMR ID list only fills the first 4 MB). About 1980 calls are kept; the oldest are
// overwritten. Flash wear is negligible: a sector is erased once per 64 calls.
#pragma once
#include <Arduino.h>
#include "modem/mmdvm.h"

namespace calllog {

enum : uint8_t { TO_ID = 0x10, TO_TG = 0x20 };

struct Rec {                       // 64 bytes in flash
  uint8_t  magic;                  // 0xA5
  uint8_t  mode;                   // mmdvm::MODE_*
  uint8_t  src;                    // low nibble: 0 RF, 1 REF, 2 NET; TO_ID / TO_TG: "to" holds only the number
  int8_t   rssi;                   // dBm, 0 = none
  uint32_t seq;
  uint32_t epoch;                  // UTC seconds, 0 if the clock was not set yet
  uint16_t frames;
  char     call[9], sfx[5], to[9], via[24];
  uint8_t  pad[1];
};

void toText(const Rec& r, char* out, size_t n);        // the destination as it was shown ("TG 505", "ID 1234567", "CQCQCQ")
void begin();                                          // find / prepare the storage (first use erases it)
void add(const mmdvm::Heard& h, uint32_t epoch);       // append one finished call
int  count();                                          // entries stored
uint32_t revision();                                   // changes whenever an entry is added or the log is cleared
void each(int limit, void (*fn)(const Rec&, void*), void* ctx);   // newest first
void clear();

}  // namespace calllog
