// PC test for src/dmr/dmr_burst.cpp.   g++ -std=c++17 -I src tools/test_dmr_burst.cpp src/dmr/dmr_burst.cpp -o test_dmr && ./test_dmr
// Ground truth: (a) bursts B..E captured from a real radio (same captures as the dmr_lc self-test, colour code 1): their EMB must equal ours;
// (b) entries of MMDVMHost's Golay(20,8,7) table; (c) full LC bursts round-trip through the interleaver and the RS check.
#include "dmr/dmr_burst.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>

static const char* const CAP[8] = {
  "01c7e8ae1a5541b8b67adde781515130605030f9154298b5c9c29ac66734217cc96f",
  "02f69be54079270dcb1be59ac463017000a000c740307da92dd4bac46476036efb0e",
  "03cef7831754330ac1daccc7a0151170603120f763556883affde482703315698799",
  "04f7b9e46350024e9a7ad5aae7235150c1b1e18077113def3ee189e62112463dd809",
  "01dde1a31532206dd2ddecc682773030604030f917425cf98d718ba47c6517a0005f",
  "02eef6815742770ab6d9dde6a277707000a000c7667038d2afdef58315727619d1dd",
  "03cef5803772060af09efcd281553130603122f767307ce6dccfe4a21714234fd2ad",
  "047c1bd11c6156042a14c48ac4213150c1f0e18036437d992fff83b4c30322546764" };

static int fails = 0;
static void check(bool ok, const char* what) { printf("%s  %s\n", ok ? "PASS" : "FAIL", what); if (!ok) fails++; }

int main() {
  // (a) real EMBs (clean capture: first 4 frames)
  int exact = 0;
  for (int f = 0; f < 8; f++) {
    uint8_t raw[34];
    for (int k = 0; k < 34; k++) { char h[3] = { CAP[f][k * 2], CAP[f][k * 2 + 1], 0 }; raw[k] = (uint8_t)strtoul(h, nullptr, 16); }
    uint8_t mine[33]; memcpy(mine, raw + 1, 33);
    dmrburst::setEmb(mine, 1, raw[0]);
    int diff = 0; for (int i = 0; i < 33; i++) diff += __builtin_popcount(mine[i] ^ raw[1 + i]);
    printf("      capture %d (B..E %d): %d differing bits\n", f, raw[0], diff);
    if (diff == 0) exact++;
    if (diff > 2) fails++;
  }
  check(exact >= 3, "EMB of real captured bursts: 3+ exact, none more than 2 bits (radio errors) apart");

  // (b) Golay table: value -> table word t; parity = low byte of t followed by the top nibble of its high byte
  const uint16_t T[8] = { 0x0000, 0xB08E, 0xE093, 0x501D, 0x70A9, 0xC027, 0x903A, 0x20B4 };
  bool g = true;
  for (int v = 0; v < 8; v++) { const uint32_t par = ((T[v] & 0xFF) << 4) | (T[v] >> 12); g &= dmrburst::slotTypeWord(0, v) == (((uint32_t)v << 12) | par); }
  const uint16_t T16[4] = { 0x7036, 0xC0B8, 0x90A5, 0x202B };
  for (int i = 0; i < 4; i++) { const int v = 16 + i; const uint32_t par = ((T16[i] & 0xFF) << 4) | (T16[i] >> 12); g &= dmrburst::slotTypeWord(v >> 4, v & 15) == (((uint32_t)v << 12) | par); }
  check(g, "slot type matches the Golay(20,8,7) reference table");
  check(dmrburst::embWord(0, 1) == 0x0273 && dmrburst::embWord(0, 2) == 0x04E5, "EMB QR(16,7,6) reference words");

  // (c) full LC round trip
  uint8_t b[33]; bool grp; uint32_t d, s; uint8_t fid, opt;
  dmrburst::buildFullLc(b, 1, dmrburst::DT_VOICE_LC_HEADER, true, 505, 1234567, 0, 0);
  check(dmrburst::parseFullLc(b, dmrburst::DT_VOICE_LC_HEADER, grp, d, s, fid, opt) && grp && d == 505 && s == 1234567, "voice LC header round trip");
  check(!dmrburst::parseFullLc(b, dmrburst::DT_TERMINATOR, grp, d, s, fid, opt), "header is refused as a terminator (different RS mask)");
  dmrburst::buildFullLc(b, 7, dmrburst::DT_TERMINATOR, false, 16777215, 1, 0, 0);
  check(dmrburst::parseFullLc(b, dmrburst::DT_TERMINATOR, grp, d, s, fid, opt) && !grp && d == 16777215 && s == 1, "private terminator round trip");
  printf("header 505 <- 1234567: "); dmrburst::buildFullLc(b, 1, 1, true, 505, 1234567, 0, 0); for (int i = 0; i < 33; i++) printf("%02x", b[i]); printf("\n");
  printf("%s\n", fails ? "FAILED" : "ALL PASS");
  return fails;
}
