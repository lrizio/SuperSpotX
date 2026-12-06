#include "dmr_lc.h"
#include "logtee.h"            // LAST include: from here on Serial is the logging tee (browser log viewer)

namespace dmrlc {

static uint32_t frag[5];                        // embedded 32-bit fragments of bursts B, C, D, E (control bytes 1..4)
static uint8_t  mask = 0;

void reset() { mask = 0; }

// The 32 embedded bits are burst bits 116..147: the centre field (burst bits 108..155) is EMB(8) + embedded(32) + EMB(8).
static uint32_t embeddedBits(const uint8_t* burst) {
  return ((uint32_t)(burst[14] & 0x0F) << 28) | ((uint32_t)burst[15] << 20) | ((uint32_t)burst[16] << 12) |
         ((uint32_t)burst[17] << 4) | (burst[18] >> 4);
}

// Extended Hamming (16,11,4) row: 11 data bits d0..d10, parity d11..d14 (equations below, verified on real rows), overall parity d15.
// Corrects one flipped bit; two errors are detected and rejected.
static bool correctRow(uint8_t* d, int& fixed) {
  const uint8_t c0 = d[0] ^ d[1] ^ d[2] ^ d[3] ^ d[5] ^ d[7] ^ d[8];
  const uint8_t c1 = d[1] ^ d[2] ^ d[3] ^ d[4] ^ d[6] ^ d[8] ^ d[9];
  const uint8_t c2 = d[2] ^ d[3] ^ d[4] ^ d[5] ^ d[7] ^ d[9] ^ d[10];
  const uint8_t c3 = d[0] ^ d[1] ^ d[2] ^ d[4] ^ d[6] ^ d[7] ^ d[10];
  const uint8_t syn = (c0 != d[11]) | ((c1 != d[12]) << 1) | ((c2 != d[13]) << 2) | ((c3 != d[14]) << 3);
  uint8_t p = 0; for (int i = 0; i < 16; i++) p ^= d[i];
  if (!syn && !p) return true;                  // clean
  if (!p) return false;                         // even overall parity but a non-zero syndrome: two errors
  if (!syn) { d[15] ^= 1; fixed++; return true; }                                   // the overall parity bit itself
  static const int8_t BIT[16] = { -1, 11, 12, 8, 13, 5, 9, 3, 14, 0, 6, 1, 10, 7, 4, 2 };   // syndrome -> bit position
  if (BIT[syn] < 0) return false;
  d[BIT[syn]] ^= 1; fixed++;
  return true;
}

// raw = 128 bits (frag1..frag4, MSB first). Matrix M[r][c] = raw[8*c + r]. Rows 0..6 are Hamming rows, row 7 is the column parity (it may
// itself be damaged and is not needed for the answer). Accept only if the 5-bit checksum matches AND the result is consistent with the
// parity row (at most 2 bad columns) AND at most 4 bits had to be corrected.
static bool decode(Lc& out) {
  uint8_t raw[128];
  for (int i = 0; i < 4; i++) for (int b = 0; b < 32; b++) raw[i * 32 + b] = (frag[i + 1] >> (31 - b)) & 1;
  uint8_t M[8][16];
  for (int r = 0; r < 8; r++) for (int c = 0; c < 16; c++) M[r][c] = raw[8 * c + r];
  int fixed = 0;
  for (int r = 0; r < 7; r++) if (!correctRow(M[r], fixed)) return false;
  if (fixed > 4) return false;
  int badCols = 0;
  for (int c = 0; c < 16; c++) { int p = 0; for (int r = 0; r < 8; r++) p ^= M[r][c]; badCols += p; }
  if (badCols > 2) return false;

  uint8_t bits[72]; int n = 0;
  for (int r = 0; r < 7; r++) for (int c = 0; c < 11; c++) { if (r >= 2 && c == 10) continue; bits[n++] = M[r][c]; }
  int chk = 0; for (int r = 2; r < 7; r++) chk = (chk << 1) | M[r][10];
  uint8_t by[9] = {0};
  for (int i = 0; i < 72; i++) by[i / 8] = (uint8_t)((by[i / 8] << 1) | bits[i]);
  int sum = 0; for (int i = 0; i < 9; i++) sum += by[i];
  if (sum % 31 != chk) return false;

  out.flco = by[0] & 0x3F; out.fid = by[1]; out.opts = by[2];
  out.dst = ((uint32_t)by[3] << 16) | ((uint32_t)by[4] << 8) | by[5];
  out.src = ((uint32_t)by[6] << 16) | ((uint32_t)by[7] << 8) | by[8];
  out.group = (out.flco == 0);                  // 0 = group voice call (talkgroup), 3 = unit-to-unit (private) call
  return true;
}

bool feed(const uint8_t* f, Lc& out) {
  const uint8_t ctl = f[0];
  if (ctl < 1 || ctl > 4) return false;         // only bursts B..E carry LC fragments
  if (ctl == 1) mask = 0;
  frag[ctl] = embeddedBits(f + 1);
  mask |= (uint8_t)(1 << ctl);
  if (ctl == 4 && mask == 0x1E) { mask = 0; return decode(out); }
  return false;
}

// The author's self-test used frames captured from a real transmission (it contains the author's DMR ID), so it is not part of this package.
bool selfTest() { Serial.println("[dmrlc] self-test not included in the build package"); return true; }

}  // namespace dmrlc
