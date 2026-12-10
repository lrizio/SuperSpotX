#include "../devname.h"
#include "dmr_voice.h"
#include "dmr_net.h"
#include "dmr_burst.h"
#include "../calib.h"
#include "config.h"
#include "../modem/mmdvm.h"
#include "../dstar/echo.h"
#ifdef DMR_TEST_HOST
#include <WiFi.h>
#include <WiFiUdp.h>
#endif
#include "logtee.h"            // LAST include: from here on Serial is the logging tee (browser log viewer)

namespace dmrvoice {

static char     note[64] = "";
static uint32_t noteMs = 0;
static void setNote(const char* s) { strlcpy(note, s, sizeof note); noteMs = millis(); }
const char* lastTxNote() { return note; }

// DMRD flag byte
enum : uint8_t { F_SLOT2 = 0x80, F_PRIVATE = 0x40, FT_VOICE = 0, FT_VOICE_SYNC = 1, FT_DATA_SYNC = 2 };
// modem control byte
enum : uint8_t { MC_VOICE_SYNC = 0x20, MC_DATA_SYNC = 0x40 };

// ── network -> radio ──
enum class Tx : uint8_t { IDLE, BUFFERING, TX, TAIL };
static const int      RING = 96;                                  // 5.8 s of audio
static const int      PREBUFFER_FRAMES = 6;
static const uint32_t PREBUFFER_MS = 500, STREAM_GAP_MS = 1500, TX_CAP_MS = 300000UL;
static Tx       tx = Tx::IDLE;
static uint8_t  (*ring)[33] = nullptr;                            // PSRAM
static int      rHead = 0, rCount = 0;
static uint32_t stream = 0, doneStream = 0, doneMs = 0, firstMs = 0, lastNetMs = 0, txStartMs = 0, tailMs = 0, lastSeq = 0, netFrames = 0;
static uint32_t netSrc = 0, netDst = 0;
static bool     netGroup = true, netEnded = false;
static int      space = 0;

bool sendingToRadio() { return tx != Tx::IDLE; }

static void push(const uint8_t* b33) {
  if (rCount >= RING) return;                                     // overflow: drop the newest
  memcpy(ring[(rHead + rCount) % RING], b33, 33); rCount++;
}
static void toIdle() { if (tx != Tx::IDLE) { doneMs = millis(); doneStream = stream; } tx = Tx::IDLE; rCount = 0; rHead = 0; netEnded = false; }

// ── radio -> network ──
static const int HOLD = 24;                                       // frames held until the caller is known (1.4 s)
static struct {
  bool     active = false, known = false, blocked = false, headerSent = false;
  dmrlc::Lc lc;
  uint8_t  held[HOLD][34];
  int      nHeld = 0;
  int      lastN = -1;                                            // voice position of the latest frame sent (0 = burst A)
  uint8_t  seq = 0;
  uint32_t id = 0, lastMs = 0, sent = 0, made = 0;
} rf;

static void netSend(uint8_t frameType, uint8_t low, const uint8_t* burst) {
  const uint8_t flags = F_SLOT2 | (rf.lc.group ? 0 : F_PRIVATE) | (uint8_t)(frameType << 4) | (low & 0x0F);
  if (dmrnet::sendDmrd(rf.seq, rf.lc.src, dmrnet::txDst(rf.lc.dst, rf.lc.group), flags, rf.id, burst)) { rf.seq++; rf.sent++; }
}
static void netSendLc(uint8_t dataType) {                         // a header / terminator we have to make ourselves
  uint8_t b[33];
  dmrburst::buildFullLc(b, mmdvm::config().dmrColorCode, dataType, rf.lc.group, dmrnet::txDst(rf.lc.dst, rf.lc.group), rf.lc.src, rf.lc.fid, rf.lc.opts);
  netSend(FT_DATA_SYNC, dataType, b); rf.made++;
}
static void forwardVoice(const uint8_t* f34) {
  const uint8_t ctl = f34[0];
  if (ctl != MC_VOICE_SYNC && (ctl < 1 || ctl > 5)) return;
  if (!rf.headerSent) { netSendLc(dmrburst::DT_VOICE_LC_HEADER); rf.headerSent = true; }
  const int n = ctl == MC_VOICE_SYNC ? 0 : ctl;
  if (n == 1 && rf.lastN == 5) {                                  // burst A did not arrive: send a silent one so the superframe stays whole
    uint8_t a[33]; dmrburst::silenceVoice(a); dmrburst::setVoiceSync(a); netSend(FT_VOICE_SYNC, 0, a); rf.made++;
  }
  netSend(n == 0 ? FT_VOICE_SYNC : FT_VOICE, (uint8_t)n, f34 + 1);
  rf.lastN = n;
}
static void forward(const uint8_t* f34) {
  if (f34[0] == (MC_DATA_SYNC | dmrburst::DT_VOICE_LC_HEADER)) {
    if (!rf.headerSent) { netSend(FT_DATA_SYNC, dmrburst::DT_VOICE_LC_HEADER, f34 + 1); rf.headerSent = true; }
  } else forwardVoice(f34);
}

static void rfIdentify(const dmrlc::Lc& lc) {
  if (!rf.active || rf.known || rf.blocked) return;
  rf.lc = lc; rf.known = true;
  if (lc.src != devname::ownId()) {
    rf.blocked = true; setNote("radio ID is not the owner's: not sent");
    Serial.printf("[dmrvoice] RF call from ID %lu NOT forwarded (only %lu may use this hotspot)\n", (unsigned long)lc.src, (unsigned long)devname::ownId());
  } else if (!dmrnet::connected()) {
    rf.blocked = true; setNote("network not connected: not sent");
  } else {
    Serial.printf("[dmrvoice] RF -> network: %s %lu\n", lc.group ? "TG" : "ID", (unsigned long)lc.dst);
    note[0] = 0;
    for (int i = 0; i < rf.nHeld; i++) forward(rf.held[i]);
  }
  rf.nHeld = 0;
}
void onRfLc(const dmrlc::Lc& lc) { rfIdentify(lc); }

static void rfEnd(const uint8_t* terminator33) {
  if (!rf.active) return;
  if (rf.known && !rf.blocked && rf.headerSent) {
    if (terminator33) netSend(FT_DATA_SYNC, dmrburst::DT_TERMINATOR, terminator33); else netSendLc(dmrburst::DT_TERMINATOR);
    Serial.printf("[dmrvoice] RF call ended: %lu packets to the network (%lu made here)\n", (unsigned long)rf.sent, (unsigned long)rf.made);
  } else if (!rf.known) Serial.println("[dmrvoice] RF call ended before the caller was decoded: nothing sent");
  rf.active = false;
}

void onRfFrame(const uint8_t* f) {
  if (!mmdvm::config().dmr || !dmrnet::enabled()) return;
  if (tx != Tx::IDLE) return;                                     // we are sending a network call to the radio: half duplex
  const uint32_t now = millis();
  const uint8_t ctl = f[0];
  const bool voice = ctl == MC_VOICE_SYNC || (ctl >= 1 && ctl <= 5);
  const bool header = ctl == (MC_DATA_SYNC | dmrburst::DT_VOICE_LC_HEADER);
  const bool term = ctl == (MC_DATA_SYNC | dmrburst::DT_TERMINATOR);
  if (rf.active && now - rf.lastMs > 1000) rfEnd(nullptr);
  if (!voice && !header && !term) return;
  if (!rf.active) {
    if (term) return;
    rf.active = true; rf.known = rf.blocked = rf.headerSent = false; rf.nHeld = 0; rf.lastN = -1; rf.seq = 0; rf.sent = rf.made = 0;
    rf.id = esp_random();
  }
  rf.lastMs = now;
  if (header || term) {                                           // the radio's own header names the caller at once
    dmrlc::Lc lc = {}; bool g;
    if (dmrburst::parseFullLc(f + 1, ctl & 0x0F, g, lc.dst, lc.src, lc.fid, lc.opts)) {
      lc.group = g; lc.flco = g ? 0 : 3;
      uint8_t mine[33]; dmrburst::buildFullLc(mine, mmdvm::config().dmrColorCode, ctl & 0x0F, g, lc.dst, lc.src, lc.fid, lc.opts);
      int diff = 0; for (int i = 0; i < 33; i++) diff += __builtin_popcount(mine[i] ^ f[1 + i]);
      Serial.printf("[dmrvoice] radio %s: %s %lu from %lu (our coder differs in %d bits)\n", header ? "header" : "terminator", g ? "TG" : "ID", (unsigned long)lc.dst, (unsigned long)lc.src, diff);
      if (header && !rf.known && !rf.blocked) {
        memcpy(rf.held[0], f, 34); if (rf.nHeld == 0) rf.nHeld = 1;
        rfIdentify(lc);
        return;
      }
    }
  }
  if (term) { rfEnd(f + 1); return; }
  if (rf.blocked) return;
  if (rf.known) { forward(f); return; }
  if (rf.nHeld == HOLD) { memmove(rf.held[0], rf.held[1], (HOLD - 1) * 34); rf.nHeld--; }
  memcpy(rf.held[rf.nHeld++], f, 34);
}
void onRfLost() { rfEnd(nullptr); }

static const char* txBlock() {
  const mmdvm::RfConfig& c = mmdvm::config();
  if (!c.dmr) return "modem not in DMR mode";
  if (echo::busy()) return "echo busy";
  if (mmdvm::info().cfg != mmdvm::CfgState::DONE) return "modem not configured";
  if (rf.active) return "radio is transmitting";
  if ((mmdvm::statusFlags() & 1) || millis() - mmdvm::info().activityMs < 400) return "modem busy (RF activity)";
  return "";
}

void onNetPacket(const uint8_t* p) {
  if (!mmdvm::config().dmr) return;
  const uint8_t flags = p[15], ft = (flags >> 4) & 3, low = flags & 0x0F;
  const uint32_t sid = ((uint32_t)p[16] << 24) | ((uint32_t)p[17] << 16) | ((uint32_t)p[18] << 8) | p[19];
  const uint32_t src = ((uint32_t)p[5] << 16) | (p[6] << 8) | p[7], dst = ((uint32_t)p[8] << 16) | (p[9] << 8) | p[10];
  const bool group = !(flags & F_PRIVATE);
  const bool header = ft == FT_DATA_SYNC && low == dmrburst::DT_VOICE_LC_HEADER;
  const bool term = ft == FT_DATA_SYNC && low == dmrburst::DT_TERMINATOR;
  const bool voice = ft == FT_VOICE_SYNC || (ft == FT_VOICE && low <= 5);
  if (!header && !term && !voice) return;                         // data / control bursts are not relayed
  if (!group && dst != devname::ownId()) return;
  const uint32_t now = millis();
  if (tx == Tx::IDLE) {
    if (term || (sid == doneStream && now - doneMs < 3000) || now - doneMs < 300 || calib::active()) return;     // no transmitting while calibrating
    if (rf.active && now - rf.lastMs < 1000) return;
    if (!ring) ring = (uint8_t (*)[33])ps_malloc(RING * 33);
    if (!ring) return;
    stream = sid; netSrc = src; netDst = dst; netGroup = group; rHead = rCount = 0; netEnded = false; netFrames = 0; firstMs = now; tx = Tx::BUFFERING;
    Serial.printf("[dmrvoice] network call %lu -> %s %lu\n", (unsigned long)src, group ? "TG" : "ID", (unsigned long)dst);
    if (!header) {                                                // joined late: the radio still needs a header
      uint8_t h[33]; dmrburst::buildFullLc(h, mmdvm::config().dmrColorCode, dmrburst::DT_VOICE_LC_HEADER, group, dst, src, 0, 0); push(h);
    }
  } else if (sid != stream || netEnded) return;                   // another call is using the channel
  lastNetMs = now; netFrames++;
  uint8_t b[33]; memcpy(b, p + 20, 33);
  const uint8_t cc = mmdvm::config().dmrColorCode;
  if (ft == FT_DATA_SYNC) { dmrburst::setDataSync(b); dmrburst::setSlotType(b, cc, low); }
  else if (ft == FT_VOICE_SYNC || low == 0) dmrburst::setVoiceSync(b);
  else dmrburst::setEmb(b, cc, low);
  push(b);
  if (term) netEnded = true;
}

static void endOnNetSide() {                                      // the stream stopped without a terminator: make one
  uint8_t t[33]; dmrburst::buildFullLc(t, mmdvm::config().dmrColorCode, dmrburst::DT_TERMINATOR, netGroup, netDst, netSrc, 0, 0);
  push(t); netEnded = true;
}

#ifdef DMR_TEST_HOST
// Bench build only: the log goes to the PC by UDP (port 62099).
static void benchLog(uint32_t now) {
  static WiFiUDP u; static uint32_t pos = 0, last = 0; static char buf[1000];
  if (now - last < 100 || WiFi.status() != WL_CONNECTED) return;
  last = now; uint32_t next; const size_t n = logtee::copySince(pos, buf, sizeof buf, &next); pos = next;
  if (n) { u.beginPacket(DMR_TEST_HOST, 62099); u.write((const uint8_t*)buf, n); u.endPacket(); }
}
// Bench build only: 5 s after the test master accepts us, replay a real captured superframe (bursts B..E; A and F are not in the capture)
// through the same path the modem uses, paced at 60 ms, so the radio -> network side can be checked without keying a radio.
static void benchReplay(uint32_t now) {
  static const char* const CAP[4] = {
    "01c7e8ae1a5541b8b67adde781515130605030f9154298b5c9c29ac66734217cc96f", "02f69be54079270dcb1be59ac463017000a000c740307da92dd4bac46476036efb0e",
    "03cef7831754330ac1daccc7a0151170603120f763556883affde482703315698799", "04f7b9e46350024e9a7ad5aae7235150c1b1e18077113def3ee189e62112463dd809" };
  static uint32_t upAt = 0, next = 0; static int i = -1; static bool done = false;
  if (done || !dmrnet::connected()) return;
  if (!upAt) upAt = now;
  if (now - upAt < 5000 || (int32_t)(now - next) < 0) return;
  next = now + 60;
  if (i < 0) { dmrlc::reset(); i = 0; }
  if (i >= 20) { done = true; onRfLost(); return; }
  uint8_t f[34]; const int k = i % 5;
  if (k == 4) { f[0] = 5; dmrburst::silenceVoice(f + 1); }
  else for (int b = 0; b < 34; b++) { char h[3] = { CAP[k][b * 2], CAP[k][b * 2 + 1], 0 }; f[b] = (uint8_t)strtoul(h, nullptr, 16); }
  dmrlc::Lc lc; if (dmrlc::feed(f, lc)) onRfLc(lc);
  onRfFrame(f);
  i++;
}
#endif

void service(uint32_t now) {
#ifdef DMR_TEST_HOST
  benchReplay(now);
  benchLog(now);
  { static uint32_t t0 = 0; static int stage = 0;                    // bench: pick a talkgroup after both audio tests, then go back to the default list
    if (!t0 && dmrnet::connected()) t0 = now;
    if (t0 && stage == 0 && now - t0 > 22000) { stage = 1; dmrnet::setTalkgroup(91); }
    if (t0 && stage == 1 && now - t0 > 28000) { stage = 2; dmrnet::setTalkgroup(0); } }
#endif
  if (note[0] && now - noteMs > 30000) note[0] = 0;
  if (rf.active && (int32_t)(now - rf.lastMs) > 1000) rfEnd(nullptr);
  if (tx != Tx::IDLE && !mmdvm::config().dmr) toIdle();
  switch (tx) {
    case Tx::IDLE: break;
    case Tx::BUFFERING:
      if (rCount >= PREBUFFER_FRAMES || netEnded || (int32_t)(millis() - firstMs) >= (int32_t)PREBUFFER_MS) {
        const char* why = txBlock();
        if (why[0]) { setNote(why); Serial.printf("[dmrvoice] network call NOT transmitted: %s\n", why); toIdle(); break; }
        note[0] = 0;
        space = mmdvm::dmrSpace(); lastSeq = mmdvm::statusSeq(); txStartMs = millis(); tx = Tx::TX;
        Serial.printf("[dmrvoice] TX to radio starting (%d frames buffered, modem space %d)\n", rCount, space);
      }
      break;
    case Tx::TX:
      if (!netEnded && ((int32_t)(millis() - lastNetMs) > (int32_t)STREAM_GAP_MS || millis() - txStartMs > TX_CAP_MS)) endOnNetSide();
      if (mmdvm::statusSeq() != lastSeq) { lastSeq = mmdvm::statusSeq(); space = mmdvm::dmrSpace(); }
      while (space > 1 && rCount > 0) { mmdvm::sendDmrData(ring[rHead]); rHead = (rHead + 1) % RING; rCount--; space--; }   // one slot kept spare
      if (netEnded && rCount == 0) {
        tx = Tx::TAIL; tailMs = millis();
        Serial.printf("[dmrvoice] network call finished (%lu packets)\n", (unsigned long)netFrames);
      }
      break;
    case Tx::TAIL:
      if ((millis() - tailMs > 1000 && !(mmdvm::statusFlags() & 1)) || millis() - tailMs > 6000) toIdle();
      break;
  }
}

}  // namespace dmrvoice
