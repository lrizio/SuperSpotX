#include "calib.h"
#include "app.h"
#include "modem/mmdvm.h"
#include "dmr/dmr_burst.h"
#include "vendor/Golay24128.h"

namespace calib {

static const uint32_t SETTLE_MS = 1200;          // after a new offset: frames are ignored while the modem is reconfigured
static const uint32_t MEASURE_MS = 2800;         // then counted (NXDN: about 12 frames a second)
static const int COARSE_N = 9, COARSE_FROM = -800, COARSE_STEP = 200;
static const int FINE_N = 11, FINE_HALF = 250, FINE_STEP = 50;
static const int YSF_MAX_ERR = 5;                // YSF: a frame is good with at most this many of its 200 header bits wrong
static const int MIN_GOOD = 10;                  // the best fine step needs this many good frames, or the answer means nothing

enum class Req : uint8_t { NONE, START, SAVE, CANCEL };
static volatile Req req = Req::NONE;
static State st = State::IDLE;
static int step = 0, retries = 0;
static uint32_t stepStart = 0;
static long prevOff = 0, curOff = 0, bestOff = 0, fineFrom = 0;
static int good = 0, all = 0;
static int gGood[FINE_N], gAll[FINE_N];          // per step of the pass in progress (FINE_N >= COARSE_N)
static const char* why = "";
static uint32_t errSum = 0;               // bit errors in the step being measured (modes that can count them)
static char whyBuf[80];

void requestStart()  { req = Req::START; }
void requestSave()   { req = Req::SAVE; }
void requestCancel() { req = Req::CANCEL; }

State state() { return st; }
bool active() { return st == State::COARSE || st == State::FINE; }
static bool ysfMode() { return mmdvm::config().ysf && !mmdvm::config().dmr; }
static bool dmrMode() { return mmdvm::config().dmr; }
bool supported() { const mmdvm::RfConfig& c = mmdvm::config(); return c.dstar || c.ysf || c.dmr || c.p25 || c.nxdn || c.m17; }
static const char* modeText() {
  const mmdvm::RfConfig& c = mmdvm::config();
  return c.dmr ? "DMR" : c.p25 ? "P25" : c.nxdn ? "NXDN 4800" : c.m17 ? "M17" : c.dstar ? "D-STAR" : "YSF";
}
// P25 sends only about 5 frames a second, so each step listens for longer
static uint32_t measureMs() { return mmdvm::config().p25 ? 4500 : MEASURE_MS; }
long offsetNow() { return curOff; }
long result() { return bestOff; }
long previous() { return prevOff; }
int stepGood() { return good; }
int stepAll() { return all; }
const char* failure() { return why; }
int progress() {
  if (st == State::COARSE) return step * 100 / (COARSE_N + FINE_N);
  if (st == State::FINE) return (COARSE_N + step) * 100 / (COARSE_N + FINE_N);
  return st == State::DONE ? 100 : 0;
}

void frame(bool ok) {
  if (!active() || millis() - stepStart < SETTLE_MS) return;
  all++; if (ok) good++;
}

// YSF: the 25 bytes after the sync word are the frame header (FICH), sent with a rate 1/2 convolutional code (K=5, interleaved).
// A Viterbi decode finds the nearest valid sequence; its distance is the number of bits received wrong.
static int fichBitErrors(const uint8_t* f120) {
  const uint8_t* p = f120 + 5;
  int m[16], next[16];
  for (int s = 0; s < 16; s++) m[s] = s ? 1000 : 0;                    // state: the last four input bits, newest in bit 0
  for (int i = 0; i < 100; i++) {
    const int n = (i % 5) * 40 + (i / 5) * 2;
    const int r0 = (p[n >> 3] >> (7 - (n & 7))) & 1, r1 = (p[(n + 1) >> 3] >> (7 - ((n + 1) & 7))) & 1;
    for (int s = 0; s < 16; s++) next[s] = 1000;
    for (int s = 0; s < 16; s++) for (int d = 0; d < 2; d++) {
      const int d1 = s & 1, d2 = (s >> 1) & 1, d3 = (s >> 2) & 1, d4 = (s >> 3) & 1;
      const int cost = m[s] + ((d ^ d3 ^ d4) != r0) + ((d ^ d1 ^ d2 ^ d4) != r1);
      const int to = ((s << 1) | d) & 15;
      if (cost < next[to]) next[to] = cost;
    }
    memcpy(m, next, sizeof m);
  }
  return m[0];                                                          // four zero tail bits end the code in state 0
}
void ysfFrame(const uint8_t* f120) {
  if (!active() || millis() - stepStart < SETTLE_MS) return;
  const int e = fichBitErrors(f120);
  errSum += e;
  frame(e <= YSF_MAX_ERR);
}

// DMR: the 48 bits in the middle of a voice burst are known. Burst A carries the voice sync word (one wrong bit allowed); bursts B..F
// carry the 16-bit colour code field, which must match one of its valid values exactly. Header and other data bursts are not counted.
static uint64_t midBits(const uint8_t* b, int from, int n) {
  uint64_t v = 0;
  for (int i = from; i < from + n; i++) v = (v << 1) | ((b[i >> 3] >> (7 - (i & 7))) & 1);
  return v;
}
void dmrFrame(const uint8_t* f) {
  if (!active() || millis() - stepStart < SETTLE_MS) return;
  const uint8_t ctl = f[0];
  const uint8_t* b = f + 1;
  if (ctl == 0x20) {                                                    // voice sync
    uint8_t ref[33] = { 0 }; dmrburst::setVoiceSync(ref);
    frame(__builtin_popcountll(midBits(b, 108, 48) ^ midBits(ref, 108, 48)) <= 1);
  } else if (ctl >= 1 && ctl <= 5) {
    const uint16_t got = (uint16_t)((midBits(b, 108, 8) << 8) | midBits(b, 148, 8));
    bool ok = false;
    for (int cc = 0; cc < 16 && !ok; cc++) for (int lcss = 0; lcss < 4 && !ok; lcss++) ok = got == dmrburst::embWord(cc, lcss);
    frame(ok);
  }
}

// Golay (24,12): how many bits of a received word are wrong (4 = more than can be corrected)
static int golayErrors(uint32_t code) {
  unsigned int out;
  if (!CGolay24128::decode24128((unsigned int)code, out)) return 4;
  return __builtin_popcount(CGolay24128::encode24128(out) ^ code);
}
// D-STAR: the first 24 bits of the voice data (spread through the 9 AMBE bytes) form a Golay word; one wrong bit allowed.
void dstarFrame(const uint8_t* a) {
  if (!active() || millis() - stepStart < SETTLE_MS) return;
  static const uint8_t POS[24] = { 0, 6, 12, 18, 24, 30, 36, 42, 48, 54, 60, 66, 1, 7, 13, 19, 25, 31, 37, 43, 49, 55, 61, 67 };
  uint32_t code = 0;
  for (int i = 0; i < 24; i++) code = (code << 1) | ((a[POS[i] >> 3] >> (7 - (POS[i] & 7))) & 1);
  const int e = golayErrors(code);
  errSum += e;
  frame(e <= 1);
}
// M17: each stream frame starts with four Golay words; at most 4 of their 96 bits may be wrong.
void m17Frame(const uint8_t* p) {
  if (!active() || millis() - stepStart < SETTLE_MS) return;
  int e = 0;
  for (int i = 0; i < 4; i++) e += golayErrors(((uint32_t)p[i * 3] << 16) | ((uint32_t)p[i * 3 + 1] << 8) | p[i * 3 + 2]);
  errSum += e;
  frame(e <= 4);
}

static void tune(long hz) {                      // not saved: only the modem's configuration changes
  mmdvm::config().rxOffsetHz = mmdvm::config().txOffsetHz = hz;
  mmdvm::startConfig();
}
static void startStep(long hz) {
  curOff = hz; good = all = 0; errSum = 0; stepStart = millis();
  tune(hz);
}
static void fail(const char* reason) {
  why = reason; st = State::FAILED; tune(prevOff);
  Serial.printf("[cal] failed: %s\n", reason);
}

static void coarseDone() {
  int mx = 0, heard = 0;
  for (int i = 0; i < COARSE_N; i++) { heard += gAll[i]; if (gGood[i] > mx) mx = gGood[i]; }
  if (!heard) { fail("No signal heard. Check the radio's mode and frequency."); return; }
  if (!mx)    { snprintf(whyBuf, sizeof whyBuf, "Signal heard, but no good frames. Check the radio is in %s.", modeText()); fail(whyBuf); return; }
  // No peak: reception is still good near BOTH ends of the range, so there is nothing to centre on (seen in D-STAR on a real radio,
  // good from -800 to +800 Hz with a few random bad steps in between). Two steps are looked at on each side for that reason.
  auto strong = [&](int i) { return gAll[i] >= 10 && gGood[i] * 100 >= gAll[i] * 60 && gGood[i] * 2 >= mx; };
  if ((strong(0) || strong(1)) && (strong(COARSE_N - 2) || strong(COARSE_N - 1))) { fail("The offset makes no clear difference to reception here, so there is nothing to adjust."); return; }
  long sum = 0, weight = 0;                      // centre of the offsets that did at least half as well as the best
  for (int i = 0; i < COARSE_N; i++) if (gGood[i] * 2 >= mx) { sum += (long)(COARSE_FROM + i * COARSE_STEP) * gGood[i]; weight += gGood[i]; }
  const long centre = (sum / weight) / FINE_STEP * FINE_STEP;
  fineFrom = centre - FINE_HALF;
  st = State::FINE; step = 0; startStep(fineFrom);
}

static void fineDone() {
  int mx = 0, at = 0;
  for (int i = 0; i < FINE_N; i++) {             // the best step: most good frames among those that were mostly good
    if (gGood[i] * 100 >= gAll[i] * 80 && gGood[i] > mx) { mx = gGood[i]; at = i; }
  }
  if (mx < MIN_GOOD) { fail("Not enough signal. Keep the PTT held and try again."); return; }
  auto isGood = [&](int i) { return gGood[i] * 100 >= gAll[i] * 80 && gGood[i] * 2 >= mx; };
  int lo = at, hi = at;
  while (lo > 0 && isGood(lo - 1)) lo--;
  while (hi < FINE_N - 1 && isGood(hi + 1)) hi++;
  bestOff = fineFrom + (long)(lo + hi) * FINE_STEP / 2;
  st = State::DONE;
  tune(bestOff);
  Serial.printf("[cal] done: good from %+ld to %+ld Hz, chosen %+ld Hz (was %+ld)\n", fineFrom + (long)lo * FINE_STEP, fineFrom + (long)hi * FINE_STEP, bestOff, prevOff);
}

void service(uint32_t now) {
  const Req r = req; req = Req::NONE;
  if (r == Req::START && !active() && supported()) {
    if (st != State::DONE) prevOff = mmdvm::config().rxOffsetHz;      // after DONE the modem holds the unsaved result
    st = State::COARSE; step = 0; retries = 0; why = "";
    Serial.printf("[cal] start, offset now %+ld Hz\n", prevOff);
    startStep(COARSE_FROM);
    return;
  }
  if (r == Req::SAVE && st == State::DONE) { appSetOffset(bestOff); st = State::IDLE; return; }
  if (r == Req::CANCEL && st != State::IDLE) {
    if (st != State::FAILED && supported()) tune(prevOff);
    st = State::IDLE; Serial.println("[cal] cancelled");
    return;
  }
  if (!active()) return;
  if (!supported()) { st = State::IDLE; return; }                     // the mode was changed: that already set its own offset
  if (now - stepStart < SETTLE_MS + measureMs()) return;

  // second pass, close to the signal: nothing at all means the radio stopped (time-out), so give that step up to two more tries
  if (st == State::FINE && !all && retries < 2) { retries++; startStep(curOff); return; }
  retries = 0;
  gGood[step] = good; gAll[step] = all;
  Serial.printf("[cal] %+5ld Hz: %d good of %d, %.1f bit errors per frame\n", curOff, good, all, all ? (double)errSum / all : 0.0);
  step++;
  if (st == State::COARSE) { if (step < COARSE_N) startStep(COARSE_FROM + (long)step * COARSE_STEP); else coarseDone(); }
  else                     { if (step < FINE_N) startStep(fineFrom + (long)step * FINE_STEP); else fineDone(); }
}

}  // namespace calib
