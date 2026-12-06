#include "dmr_burst.h"
#include <string.h>

namespace dmrburst {

// Burst = 264 bits: info(98) slot-type(10) sync/embedded(48) slot-type(10) info(98). Bit 0 = MSB of byte 0.
static inline int getBit(const uint8_t* p, int i) { return (p[i >> 3] >> (7 - (i & 7))) & 1; }
static inline void putBit(uint8_t* p, int i, int v) { const uint8_t m = 0x80 >> (i & 7); if (v) p[i >> 3] |= m; else p[i >> 3] &= ~m; }
static void putBits(uint8_t* p, int at, int n, uint64_t v) { for (int i = 0; i < n; i++) putBit(p, at + i, (v >> (n - 1 - i)) & 1); }

void setVoiceSync(uint8_t* b) { putBits(b, 108, 48, 0x7F7D5DD57DFDULL); }
void setDataSync(uint8_t* b)  { putBits(b, 108, 48, 0xD5D7F77FD757ULL); }

static uint32_t polyRem(uint32_t v, uint32_t gen, int genDeg, int topBit) {
  for (int i = topBit; i >= genDeg; i--) if (v & (1UL << i)) v ^= gen << (i - genDeg);
  return v;
}
static int parity32(uint32_t v) { int p = 0; while (v) { p ^= v & 1; v >>= 1; } return p; }

uint16_t embWord(uint8_t cc, uint8_t lcss) {                      // 7 data bits (CC, PI=0, LCSS) + 8 check bits + parity
  const uint32_t d = ((cc & 0x0F) << 3) | (lcss & 3);
  const uint32_t r = polyRem(d << 8, 0x139, 8, 14);
  const uint32_t w = (d << 8) | r;
  return (uint16_t)((w << 1) | parity32(w));
}

void setEmb(uint8_t* b, uint8_t cc, uint8_t voiceN) {
  static const uint8_t LCSS[6] = { 0, 1, 3, 3, 2, 0 };            // B first fragment, C/D continuation, E last, F none
  const uint16_t w = embWord(cc, LCSS[voiceN < 6 ? voiceN : 0]);
  putBits(b, 108, 8, w >> 8);
  putBits(b, 148, 8, w & 0xFF);
}

uint32_t slotTypeWord(uint8_t cc, uint8_t dt) {                   // Golay(20,8,7): 8 data + 11 check bits + parity
  const uint32_t d = ((cc & 0x0F) << 4) | (dt & 0x0F);
  const uint32_t r = polyRem(d << 11, 0xC75, 11, 18);
  const uint32_t w = (d << 11) | r;
  return (w << 1) | parity32(w);
}

void setSlotType(uint8_t* b, uint8_t cc, uint8_t dt) {
  const uint32_t w = slotTypeWord(cc, dt);
  putBits(b, 98, 10, w >> 10);
  putBits(b, 156, 10, w & 0x3FF);
}

void silenceVoice(uint8_t* b) {
  static const uint8_t SIL[33] = { 0xB9,0xE8,0x81,0x52,0x61,0x73,0x00,0x2A,0x6B,0xB9,0xE8,0x81,0x52,0x60,0x00,0x00,0x00,0x00,0x00,0x01,0x73,0x00,
                                   0x2A,0x6B,0xB9,0xE8,0x81,0x52,0x61,0x73,0x00,0x2A,0x6B };
  memcpy(b, SIL, 33);
}

// ── Reed-Solomon (12,9) over GF(256), x^8+x^4+x^3+x^2+1 ──
static uint8_t gmul(uint8_t a, uint8_t b) {
  uint8_t r = 0;
  while (b) { if (b & 1) r ^= a; const bool hi = a & 0x80; a <<= 1; if (hi) a ^= 0x1D; b >>= 1; }
  return r;
}
static void rs129(const uint8_t* d9, uint8_t* par3) {            // par3 in transmission order
  static const uint8_t G[3] = { 64, 56, 14 };
  uint8_t r[3] = { 0, 0, 0 };
  for (int i = 0; i < 9; i++) {
    const uint8_t fb = d9[i] ^ r[2];
    r[2] = r[1] ^ gmul(G[2], fb);
    r[1] = r[0] ^ gmul(G[1], fb);
    r[0] = gmul(G[0], fb);
  }
  par3[0] = r[2]; par3[1] = r[1]; par3[2] = r[0];
}

// ── BPTC(196,96): 13 rows x 15 columns (+ 1 spare bit), Hamming (15,11) rows, Hamming (13,9) columns, interleave i*181 mod 196 ──
static void ham15113(uint8_t* d) {
  d[11] = d[0]^d[1]^d[2]^d[3]^d[5]^d[7]^d[8];
  d[12] = d[1]^d[2]^d[3]^d[4]^d[6]^d[8]^d[9];
  d[13] = d[2]^d[3]^d[4]^d[5]^d[7]^d[9]^d[10];
  d[14] = d[0]^d[1]^d[2]^d[4]^d[6]^d[7]^d[10];
}
static void ham1393(uint8_t* d) {
  d[9]  = d[0]^d[1]^d[3]^d[5]^d[6];
  d[10] = d[0]^d[1]^d[2]^d[4]^d[6]^d[7];
  d[11] = d[0]^d[1]^d[2]^d[3]^d[5]^d[7]^d[8];
  d[12] = d[0]^d[2]^d[4]^d[5]^d[8];
}
// positions (in the de-interleaved 196-bit block) of the 96 data bits: row 0 holds 8 (after 4 reserved bits), rows 1..8 hold 11 each
static int dataPos(int k) { if (k < 8) return 4 + k; k -= 8; return 16 + (k / 11) * 15 + (k % 11); }
static int infoBit(int i) { return i < 98 ? i : 166 + (i - 98); }     // channel bit i of 196 -> burst bit

static void bptcEncode(const uint8_t* d12, uint8_t* burst) {
  uint8_t m[196] = { 0 };
  for (int k = 0; k < 96; k++) m[dataPos(k)] = getBit(d12, k);
  for (int r = 0; r < 9; r++) ham15113(m + r * 15 + 1);
  for (int c = 0; c < 15; c++) {
    uint8_t col[13];
    for (int r = 0; r < 13; r++) col[r] = m[c + 1 + r * 15];
    ham1393(col);
    for (int r = 0; r < 13; r++) m[c + 1 + r * 15] = col[r];
  }
  for (int a = 0; a < 196; a++) putBit(burst, infoBit((a * 181) % 196), m[a]);
}
static void bptcExtract(const uint8_t* burst, uint8_t* d12) {      // no error correction
  memset(d12, 0, 12);
  for (int k = 0; k < 96; k++) { const int a = dataPos(k); putBit(d12, k, getBit(burst, infoBit((a * 181) % 196))); }
}

static uint8_t lcMask(uint8_t dt) { return dt == DT_TERMINATOR ? 0x99 : 0x96; }

void buildFullLc(uint8_t* b, uint8_t cc, uint8_t dt, bool group, uint32_t dst, uint32_t src, uint8_t fid, uint8_t opts) {
  uint8_t d[12] = { (uint8_t)(group ? 0 : 3), fid, opts, (uint8_t)(dst >> 16), (uint8_t)(dst >> 8), (uint8_t)dst,
                    (uint8_t)(src >> 16), (uint8_t)(src >> 8), (uint8_t)src, 0, 0, 0 };
  rs129(d, d + 9);
  for (int i = 9; i < 12; i++) d[i] ^= lcMask(dt);
  memset(b, 0, 33);
  bptcEncode(d, b);
  setDataSync(b);
  setSlotType(b, cc, dt);
}

bool parseFullLc(const uint8_t* b, uint8_t dt, bool& group, uint32_t& dst, uint32_t& src, uint8_t& fid, uint8_t& opts) {
  uint8_t d[12], par[3];
  bptcExtract(b, d);
  rs129(d, par);
  for (int i = 0; i < 3; i++) if ((uint8_t)(d[9 + i] ^ lcMask(dt)) != par[i]) return false;
  group = (d[0] & 0x3F) == 0; fid = d[1]; opts = d[2];
  dst = ((uint32_t)d[3] << 16) | ((uint32_t)d[4] << 8) | d[5];
  src = ((uint32_t)d[6] << 16) | ((uint32_t)d[7] << 8) | d[8];
  return true;
}

}  // namespace dmrburst
