#include "../devname.h"
#include "mmdvm.h"
#include "../dstar/echo.h"
#include "../dmr/dmr_lc.h"
#include "../dmr/dmr_voice.h"
#include "../dmr/dmr_db.h"
#include "../dstar/dextra.h"
#include "../ysf/ysf_net.h"
#include "../dv/dv_link.h"
#include "../calib.h"
#include "config.h"
#include "logtee.h"            // LAST include: from here on Serial is the logging tee (browser log viewer)

namespace mmdvm {

static HardwareSerial& S = Serial1;
static Info st;
static RfConfig cfg;
static int rstPinNo = -1;
static uint8_t buf[256];
static int idx = 0, expectLen = 0;
static uint32_t lastByteMs = 0;
static bool ackFreq = false, ackCfg = false;
static uint32_t cfgSentMs = 0;
static const uint8_t YSF_SYNC[5] = { 0xD4, 0x71, 0xC9, 0x63, 0x4D };
// Raw DMR frame capture of the latest transmission (for developing/validating the LC decoder): the first 16 frames, the last 8 frames,
// and a histogram of the control byte (first payload byte). A new transmission is detected by a gap of more than 1 s.
static uint8_t dmrFirst[16][34], dmrLast[8][34];
static int dmrNFirst = 0, dmrNLast = 0, dmrLastPos = 0;
static uint32_t dmrCtl[256], dmrCapMs = 0;
static void dmrCapture(const uint8_t* pl, int pn) {
  if (pn != 34) return;
  uint32_t now = millis();
  if (now - dmrCapMs > 1000) { dmrNFirst = 0; dmrNLast = 0; dmrLastPos = 0; memset(dmrCtl, 0, sizeof dmrCtl); }
  dmrCapMs = now;
  dmrCtl[pl[0]]++;
  if (dmrNFirst < 16) memcpy(dmrFirst[dmrNFirst++], pl, 34);
  memcpy(dmrLast[dmrLastPos], pl, 34);
  dmrLastPos = (dmrLastPos + 1) % 8;
  if (dmrNLast < 8) dmrNLast++;
}
void dmrDump() {
  Serial.printf("[dmrcap] first %d frames:\n", dmrNFirst);
  for (int i = 0; i < dmrNFirst; i++) {
    char h[80]; for (int k = 0; k < 34; k++) sprintf(h + k * 2, "%02x", dmrFirst[i][k]);
    Serial.printf("[dmrcap] F%d %s\n", i, h);
  }
  Serial.printf("[dmrcap] last %d frames (oldest first):\n", dmrNLast);
  for (int i = 0; i < dmrNLast; i++) {
    int idx = (dmrLastPos - dmrNLast + i + 16) % 8;
    char h[80]; for (int k = 0; k < 34; k++) sprintf(h + k * 2, "%02x", dmrLast[idx][k]);
    Serial.printf("[dmrcap] L%d %s\n", i, h);
  }
  Serial.print("[dmrcap] control byte histogram:");
  for (int i = 0; i < 256; i++) if (dmrCtl[i]) Serial.printf(" %02x:%lu", i, (unsigned long)dmrCtl[i]);
  Serial.println();
}

static uint32_t statusCounter = 0;
static uint32_t txActMs = 0, lastIdleCmdMs = 0;     // last time we fed the modem a transmission / told it to go idle

RfConfig& config() { return cfg; }
const Info& info() { return st; }

void begin(int rxPin, int txPin, int rstPin, uint32_t baud) {
  rstPinNo = rstPin;
  S.setRxBufferSize(4096);          // the Nextion redraw can block the main loop for ~1 s; 11.5 KB/s of modem data must not overflow
  S.begin(baud, SERIAL_8N1, rxPin, txPin);
}

void resetModem() {
  if (rstPinNo < 0) return;
  pinMode(rstPinNo, OUTPUT);
  digitalWrite(rstPinNo, LOW);
  delay(50);
  pinMode(rstPinNo, INPUT);
  idx = 0;
}

// True from a valid D-STAR header until the end marker / lost lock. The modem can also lock on a bare voice-sync pattern in noise and then
// stream ~100 empty "voice" frames before it reports lost; those happen outside a call and are counted as dstarNoise instead.
static bool dstarInCall = false;

void clearInfo() {
  dstarInCall = false;
  Info n;
  n.rxBytes = st.rxBytes; n.txBytes = st.txBytes;
  st = n;
  ackFreq = ackCfg = false;
}

void clearCounters() {
  st.dstarHdr = st.dstarData = st.dstarEot = st.dstarLost = st.dstarNoise = 0;
  st.ysfData = st.ysfLost = st.ysfSync = 0;
  st.dmrData = st.dmrLost = st.dmrSlot2 = 0;
  st.p25Data = st.p25Lost = st.nxdnData = st.nxdnLost = st.m17Data = st.m17Lost = 0;
  st.heardCount = 0;
  for (auto& h : st.heard) h = Heard();
}

static void sendRaw(const uint8_t* f, int n) { S.write(f, n); st.txBytes += n; }
static void sendCmd(uint8_t cmd) { const uint8_t f[3] = { 0xE0, 3, cmd }; sendRaw(f, 3); }
void requestVersion() { sendCmd(CMD_GET_VERSION); }
void requestStatus()  { st.statusReqs++; sendCmd(CMD_GET_STATUS); }
uint32_t takeGapMax() { const uint32_t g = st.gapMaxMs; st.gapMaxMs = 0; return g; }

bool sendDStarHeader(const uint8_t* h41) {
  uint8_t f[44]; f[0] = 0xE0; f[1] = 44; f[2] = CMD_DSTAR_HEADER; memcpy(f + 3, h41, 41);
  txActMs = millis(); sendRaw(f, 44); return true;
}
bool sendDStarData(const uint8_t* d12) {
  uint8_t f[15]; f[0] = 0xE0; f[1] = 15; f[2] = CMD_DSTAR_DATA; memcpy(f + 3, d12, 12);
  txActMs = millis(); sendRaw(f, 15); return true;
}
// ── YSF receive-offset sweep (serial 'O'): finds the RX frequency offset with the fewest sync-bit errors / most frames ──
static const int32_t SW_OFF[9] = { 0, -500, 500, -1000, 1000, -2000, 2000, -3000, 3000 };
static struct { bool armed, on; int idx; uint32_t t0, frames[9], err[9]; } sw;
void ysfSweep() { memset(&sw, 0, sizeof sw); sw.armed = true; cfg.rxOffsetHz = 0; Serial.println("[sweep] armed: key a C4FM transmission and hold it for about 50 s"); }
static int bitsDiff(const uint8_t* a, const uint8_t* b, int n) { int c = 0; for (int i = 0; i < n; i++) c += __builtin_popcount(a[i] ^ b[i]); return c; }
static void sweepFrame(const uint8_t* f) {
  if (sw.armed) { sw.armed = false; sw.on = true; sw.idx = 0; sw.t0 = millis(); Serial.println("[sweep] started"); }
  if (!sw.on || st.cfg != CfgState::DONE) return;
  sw.frames[sw.idx]++; sw.err[sw.idx] += bitsDiff(f, YSF_SYNC, 5);
}
static void sweepService(uint32_t now) {
  if (!sw.on || now - sw.t0 < 5000) return;
  Serial.printf("[sweep] offset %+5ld Hz: %3lu frames, %.2f sync bit errors per frame\n", (long)SW_OFF[sw.idx], (unsigned long)sw.frames[sw.idx], sw.frames[sw.idx] ? (double)sw.err[sw.idx] / sw.frames[sw.idx] : 0.0);
  if (++sw.idx < 9) { cfg.rxOffsetHz = SW_OFF[sw.idx]; startConfig(); sw.t0 = now; return; }
  int best = -1; double be = 1e9;                                   // fewest sync bit errors among steps with at least 20 frames
  for (int i = 0; i < 9; i++) if (sw.frames[i] >= 20) { double e = (double)sw.err[i] / sw.frames[i]; if (e < be) { be = e; best = i; } }
  if (best < 0) { best = 0; for (int i = 1; i < 9; i++) if (sw.frames[i] > sw.frames[best]) best = i; }
  Serial.printf("[sweep] done: best offset %+ld Hz (%lu frames); applying it\n", (long)SW_OFF[best], (unsigned long)sw.frames[best]);
  sw.on = false; cfg.rxOffsetHz = cfg.txOffsetHz = SW_OFF[best]; startConfig();
}

void sendDStarEot() { txActMs = millis(); sendCmd(CMD_DSTAR_EOT); }
bool sendYsfData(const uint8_t* f120) { uint8_t f[124]; f[0] = 0xE0; f[1] = 124; f[2] = CMD_YSF_DATA; f[3] = 0x00; memcpy(f + 4, f120, 120); txActMs = millis(); sendRaw(f, 124); return true; }   // the modem wants 121 bytes: a zero byte, then the 120-byte frame (NAK err 4 otherwise)
bool sendDmrData(const uint8_t* b33) { uint8_t f[37]; f[0] = 0xE0; f[1] = 37; f[2] = CMD_DMR_DATA2; f[3] = 0x00; memcpy(f + 4, b33, 33); txActMs = millis(); sendRaw(f, 37); return true; }   // simplex TX uses DMR_DATA2: a control byte, then the burst
uint8_t dmrSpace() { return st.statusLen > 5 ? st.status[5] : 0; }      // free frame slots (DMR "slot 2" space in the status reply)
uint8_t ysfSpace() { return st.statusLen > 6 ? st.status[6] : 0; }
void setMode(uint8_t mode) { const uint8_t f[4] = { 0xE0, 4, CMD_SET_MODE, mode }; sendRaw(f, 4); }
uint8_t dstarSpace() { return st.statusLen > 3 ? st.status[3] : 0; }
uint8_t p25Space()  { return st.statusLen > 7 ? st.status[7] : 0; }
uint8_t nxdnSpace() { return st.statusLen > 8 ? st.status[8] : 0; }
uint8_t m17Space()  { return st.statusLen > 10 ? st.status[10] : 0; }
bool sendFrame(uint8_t cmd, const uint8_t* data, int len) {
  uint8_t f[3 + 220];
  if (len < 0 || len > 220) return false;
  f[0] = 0xE0; f[1] = len + 3; f[2] = cmd; memcpy(f + 3, data, len);
  txActMs = millis(); sendRaw(f, len + 3); return true;
}
// "MMDVM_HS_Hat-v1.5.2 20201108 ..." -> 1.5; 0 if the text has no version
static int fwVersion10() {
  const char* v = strstr(st.desc, "-v"); if (!v) return 0;
  int a = 0, b = 0; return sscanf(v + 2, "%d.%d", &a, &b) == 2 ? a * 10 + b : 0;
}
bool modeSupported(int sel) {
  if (sel != 6) return true;
  const int v = fwVersion10();
  return v == 0 || v >= 16;
}
static bool m17On() { return cfg.m17 && modeSupported(6); }
void pushHeardRf(uint8_t mode, const char* call, const char* to) {
  for (int i = HEARD_N - 1; i > 0; i--) st.heard[i] = st.heard[i - 1];
  Heard& e = st.heard[0]; e = Heard();
  strlcpy(e.my, call, sizeof e.my); strlcpy(e.ur, to, sizeof e.ur);
  e.ms = millis(); e.mode = mode; e.frames = 1;
  if (st.heardCount < HEARD_N) st.heardCount++;
}
void updateHeardRf(uint8_t mode, uint16_t frames) { if (st.heardCount && st.heard[0].isRf() && st.heard[0].mode == mode) st.heard[0].frames = frames; }
uint32_t statusSeq() { return statusCounter; }

static uint8_t pct(int p) { float v = p * 2.55f + 0.5f; return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v; }
static void put32(uint8_t* p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }

static void sendFreq() {                 // 17 bytes, as CModem::setFrequency()
  uint8_t f[17] = {0};
  f[0] = 0xE0; f[1] = 17; f[2] = CMD_SET_FREQ; f[3] = 0;
  put32(f + 4, (uint32_t)((int64_t)cfg.rxHz + cfg.rxOffsetHz));
  put32(f + 8, (uint32_t)((int64_t)cfg.txHz + cfg.txOffsetHz));
  f[12] = pct(cfg.powerPct);
  put32(f + 13, 433000000UL);            // POCSAG frequency: unused, MMDVMHost's default
  sendRaw(f, 17);
}

static void sendConfig() {               // 26 bytes, as CModem::setConfig1(); mode byte = idle
  uint8_t f[26] = {0};
  f[0] = 0xE0; f[1] = 26; f[2] = CMD_SET_CONFIG;
  f[3] = (cfg.rxInvert ? 0x01 : 0) | (cfg.txInvert ? 0x02 : 0) | (cfg.pttInvert ? 0x04 : 0) | (cfg.ysfLoDev ? 0x08 : 0)
       | 0x80;                           // 0x80 = simplex (the Hat build has no duplex; without it the modem NAKs 6)
  f[4] = (cfg.dstar ? 0x01 : 0) | (cfg.dmr ? 0x02 : 0) | (cfg.ysf ? 0x04 : 0) | (cfg.p25 ? 0x08 : 0) | (cfg.nxdn ? 0x10 : 0)
       | (m17On() ? 0x40 : 0);           // POCSAG stays disabled
  f[5] = cfg.txDelayMs / 10;
  f[6] = MODE_IDLE;
  f[7] = pct(cfg.rxLevel);
  f[8] = pct(cfg.cwIdLevel);
  f[9] = cfg.dmrColorCode;               // DMR colour code
  f[10] = cfg.dmrDelay;                  // DMR delay
  f[11] = 128;                           // was OscOffset
  f[12] = pct(cfg.dstarTxLevel);
  f[13] = pct(cfg.dmrTxLevel);           // DMR TX level
  f[14] = pct(cfg.ysfTxLevel);
  f[15] = pct(cfg.p25TxLevel);
  f[16] = (uint8_t)(cfg.txDc + 128);
  f[17] = (uint8_t)(cfg.rxDc + 128);
  f[18] = pct(cfg.nxdnTxLevel);
  f[19] = 4;                             // YSF TX hang (MMDVMHost default)
  f[20] = pct(50);                       // POCSAG TX level (unused)
  f[21] = pct(50);                       // FM TX level (unused)
  f[22] = 5; f[23] = 5;                  // P25 / NXDN TX hang
  f[24] = pct(cfg.m17TxLevel);           // M17 TX level and hang: read by firmware 1.6+, ignored by older
  f[25] = 5;
  sendRaw(f, 26);
}

void startConfig() {
  ackFreq = ackCfg = false;
  st.cfg = CfgState::WAIT_FREQ;
  st.cfgTries = 1;
  st.lastNakCmd = st.lastNakErr = 0;
  sendFreq();
  cfgSentMs = millis();
  Serial.printf("[modem] SET_FREQ rx=%lu tx=%lu power=%u%%\n",
                (unsigned long)(cfg.rxHz + cfg.rxOffsetHz), (unsigned long)(cfg.txHz + cfg.txOffsetHz), cfg.powerPct);
}

// the status reply reports M17 as 0x80, although the configuration byte enables it with 0x40
static uint8_t expectedModes() { return (cfg.dstar ? 0x01 : 0) | (cfg.dmr ? 0x02 : 0) | (cfg.ysf ? 0x04 : 0) | (cfg.p25 ? 0x08 : 0) | (cfg.nxdn ? 0x10 : 0) | (m17On() ? 0x80 : 0); }

void service(uint32_t now) {
  sweepService(now);
  { static uint32_t failedAt = 0;                                  // a failed configuration (a modem that was out of step at start-up) is retried every 8 s
    if (st.cfg == CfgState::FAILED) { if (!failedAt) failedAt = now; else if (now - failedAt > 8000) { failedAt = 0; Serial.println("[modem] retrying the configuration"); startConfig(); } }
    else failedAt = 0; }
  // activityMs (set by poll) and cfgSentMs (set by startConfig) can be newer than the caller's clock, and "now - them" would then
  // wrap: the modem could be set idle in the middle of a reception, or a configuration command repeated at once. Read the clock again.
  now = millis();
  // Mode hang, like MMDVMHost: after a transmission the modem stays in its digital mode until the host sets idle. Without
  // this it sat in D-STAR state forever after the first echo (found 2026-11-20: later echoes were refused).
  if (st.cfg == CfgState::DONE && st.gotStatus && statusState() != 0 && !(statusFlags() & 1)) {
    uint32_t last = st.activityMs > txActMs ? st.activityMs : txActMs;
    if (now - last > 3000 && now - lastIdleCmdMs > 1500) {
      lastIdleCmdMs = now;
      setMode(MODE_IDLE);
      Serial.println("[modem] mode hang expired: set idle");
    }
  }
  switch (st.cfg) {
    case CfgState::WAIT_FREQ:
      if (ackFreq) { sendConfig(); cfgSentMs = now; st.cfg = CfgState::WAIT_CFG; st.cfgTries = 1; Serial.println("[modem] SET_FREQ acked, SET_CONFIG sent"); }
      else if (now - cfgSentMs > 700) {
        if (st.cfgTries >= 3) { st.cfg = CfgState::FAILED; Serial.println("[modem] SET_FREQ failed (no ACK)"); }
        else { st.cfgTries++; sendFreq(); cfgSentMs = now; }
      }
      break;
    case CfgState::WAIT_CFG:
      if (ackCfg) { st.cfg = CfgState::DONE; Serial.println("[modem] SET_CONFIG acked: configured"); }
      else if (now - cfgSentMs > 700) {
        if (st.cfgTries >= 3) { st.cfg = CfgState::FAILED; Serial.println("[modem] SET_CONFIG failed (no ACK)"); }
        else { st.cfgTries++; sendConfig(); cfgSentMs = now; }
      }
      break;
    default: break;
  }
}

// Longest printable run of the version reply (the description string).
static void extractDesc(const uint8_t* p, int n, char* out, int outSize) {
  int bestStart = 0, bestLen = 0, curStart = 0, curLen = 0;
  for (int i = 0; i < n; i++) {
    if (p[i] >= 0x20 && p[i] < 0x7F) { if (curLen == 0) curStart = i; curLen++; if (curLen > bestLen) { bestLen = curLen; bestStart = curStart; } }
    else curLen = 0;
  }
  if (bestLen > outSize - 1) bestLen = outSize - 1;
  memcpy(out, p + bestStart, bestLen);
  out[bestLen] = 0;
}

// Copy n bytes of a D-STAR callsign field to a NUL-terminated string, trailing spaces trimmed, non-printables as '?'.
static void field(const uint8_t* p, int n, char* out) {
  for (int i = 0; i < n; i++) out[i] = (p[i] >= 0x20 && p[i] < 0x7F) ? (char)p[i] : '?';
  out[n] = 0;
  for (int i = n - 1; i >= 0 && out[i] == ' '; i--) out[i] = 0;
}

static void pushHeard(const uint8_t* h) {    // 41-byte radio header: flags[3] RPT2[8] RPT1[8] UR[8] MY[8] SFX[4] CRC[2]
  for (int i = HEARD_N - 1; i > 0; i--) st.heard[i] = st.heard[i - 1];
  Heard& e = st.heard[0];
  e = Heard();
  for (int i = 0; i < 41; i++) e.raw[i] = (h[i] >= 0x20 && h[i] < 0x7F) ? (char)h[i] : '.';
  field(h + 3, 8, e.rpt2); field(h + 11, 8, e.rpt1); field(h + 19, 8, e.ur); field(h + 27, 8, e.my); field(h + 35, 4, e.sfx);
  e.ms = millis(); e.mode = MODE_DSTAR;
  if (st.heardCount < HEARD_N) st.heardCount++;
}

// A DMR call whose LC has just been decoded goes into the same heard list: my = source (our own ID shows as our callsign), ur = TG / ID.
static void pushHeardDmr(const dmrlc::Lc& lc) {
  for (int i = HEARD_N - 1; i > 0; i--) st.heard[i] = st.heard[i - 1];
  Heard& e = st.heard[0];
  e = Heard();
  if (lc.src == devname::ownId()) strlcpy(e.my, devname::ownCall(), sizeof e.my); else if (dmrdb::lookup(lc.src, e.my, sizeof e.my)) {} else snprintf(e.my, sizeof e.my, "%lu", (unsigned long)lc.src);
  snprintf(e.ur, sizeof e.ur, "%s %lu", lc.group ? "TG" : "ID", (unsigned long)lc.dst);
  snprintf(e.rpt1, sizeof e.rpt1, "slot 2");
  e.ms = millis(); e.mode = MODE_DMR;
  if (st.heardCount < HEARD_N) st.heardCount++;
}

int rssiDbm(uint16_t raw) { return raw == 0 ? 0 : -(int)raw; }
static void noteRssi(const uint8_t* p) {                 // two bytes appended by the modem to each received frame
  const uint16_t r = (uint16_t)((p[0] << 8) | p[1]);
  if (r == 0 || r > 400) return;
  st.rssiRaw = r; st.rssiMs = millis();
  if (st.heardCount && st.heard[0].isRf()) st.heard[0].rssi = r;
}
void pushHeardNet(uint8_t mode, const char* call, const char* sfx, const char* to, const char* via, const char* tag) {
  for (int i = HEARD_N - 1; i > 0; i--) st.heard[i] = st.heard[i - 1];
  Heard& e = st.heard[0]; e = Heard();
  strlcpy(e.my, call, sizeof e.my); strlcpy(e.sfx, sfx ? sfx : "", sizeof e.sfx); strlcpy(e.ur, to, sizeof e.ur);
  strlcpy(e.via, via, sizeof e.via); strlcpy(e.src, tag, sizeof e.src);
  e.ms = millis(); e.mode = mode;
  if (st.heardCount < HEARD_N) st.heardCount++;
}
void updateHeardNet(uint16_t frames) { if (st.heardCount && !st.heard[0].isRf()) st.heard[0].frames = frames; }

static uint8_t statusAt(int i) { return i < st.statusLen ? st.status[i] : 0; }
uint8_t statusModes() { return statusAt(0); }
uint8_t statusState() { return statusAt(1); }
uint8_t statusFlags() { return statusAt(2); }
const char* stateName(uint8_t s) {
  switch (s) { case 0: return "IDLE"; case 1: return "D-STAR"; case 3: return "YSF"; case 4: return "P25"; case 5: return "NXDN"; case 7: return "M17";
               case 2: return "DMR"; default: return (s >= 90) ? "CAL" : "?"; }
}

// P25 / NXDN / M17 frames go to their link in MMDVMHost's form: a tag byte, then the modem's payload (flag byte, frame, RSSI)
static void handleDv(uint8_t cmd, const uint8_t* pl, int pn) {
  uint8_t d[256];
  if (pn > (int)sizeof d - 1) return;
  const bool lost = cmd == CMD_P25_LOST || cmd == CMD_NXDN_LOST || cmd == CMD_M17_LOST;
  d[0] = lost ? 2 : cmd == CMD_M17_EOT ? 3 : (cmd == CMD_P25_HDR || cmd == CMD_M17_LINK_SETUP) ? 0 : 1;     // TAG_HEADER 0, DATA 1, LOST 2, EOT 3
  memcpy(d + 1, pl, pn);
  const int sel = cmd < CMD_NXDN_DATA ? 4 : cmd < CMD_M17_LINK_SETUP ? 5 : 6;
  uint32_t& count = sel == 4 ? (lost ? st.p25Lost : st.p25Data) : sel == 5 ? (lost ? st.nxdnLost : st.nxdnData) : (lost ? st.m17Lost : st.m17Data);
  count++;
  st.activityMs = millis();
  if (!lost) st.activityMode = sel == 4 ? MODE_P25 : sel == 5 ? MODE_NXDN : MODE_M17;
  dv::Link* l = dv::forSel(sel);
  if (l) l->onRf(d, pn + 1);
  // RSSI: two bytes after the frame (48 bytes for NXDN and M17, 216 for a P25 voice unit), after the flag byte
  const int want = sel == 4 ? 217 : 49;
  if (!lost && pn == want + 2) noteRssi(pl + want);
  if (!lost && (count == 1 || count % 50 == 0)) Serial.printf("[%s] RX frames=%lu len=%d\n", sel == 4 ? "p25" : sel == 5 ? "nxdn" : "m17", (unsigned long)count, pn);
}

static void handle(const uint8_t* f, int len) {
  uint8_t cmd = f[2];
  const uint8_t* pl = f + 3;
  int pn = len - 3;
  st.frames++;
  { const uint32_t t = millis(); if (st.lastRxMs && t - st.lastRxMs > st.gapMaxMs) st.gapMaxMs = t - st.lastRxMs; st.lastRxMs = t; }
  switch (cmd) {
    case CMD_GET_VERSION:
      if (pn >= 1) {
        st.proto = pl[0];
        extractDesc(pl + 1, pn - 1, st.desc, sizeof st.desc);
        if (!st.gotVersion) Serial.printf("[modem] version: proto=%u desc='%s'\n", st.proto, st.desc);
        st.gotVersion = true;
      }
      break;
    case CMD_GET_STATUS:
      st.statusReps++;
      st.statusLen = pn > (int)sizeof st.status ? sizeof st.status : pn;
      memcpy(st.status, pl, st.statusLen);
      st.gotStatus = true;
      st.statusMs = millis();
      statusCounter++;
      // A configured modem reports exactly our enabled-mode mask; anything else means it rebooted -> configure again.
      if (st.cfg == CfgState::DONE && statusModes() != expectedModes()) {
        st.reconfigs++;
        Serial.printf("[modem] mode mask %02X != %02X: modem lost its config, re-configuring\n", statusModes(), expectedModes());
        startConfig();
      }
      break;
    case CMD_ACK:
      st.acks++;
      if (pn >= 1) { if (pl[0] == CMD_SET_FREQ) ackFreq = true; else if (pl[0] == CMD_SET_CONFIG) ackCfg = true; }
      break;
    case CMD_NAK:
      st.naks++;
      st.lastNakCmd = pn > 0 ? pl[0] : 0; st.lastNakErr = pn > 1 ? pl[1] : 0;
      Serial.printf("[modem] NAK cmd=0x%02X err=%u\n", st.lastNakCmd, st.lastNakErr);
      if (st.cfg == CfgState::WAIT_FREQ || st.cfg == CfgState::WAIT_CFG) st.cfg = CfgState::FAILED;
      break;
    case CMD_DSTAR_HEADER:
      if (calib::active()) break;                                       // offset calibration: nothing is recorded or forwarded
      if (pn >= 41) {
        st.dstarHdr++; st.activityMs = millis(); st.activityMode = MODE_DSTAR;
        dstarInCall = true;
        pushHeard(pl);
        if (pn >= 43) noteRssi(pl + 41);
        { static int lg = 0; if (lg++ < 3) Serial.printf("[rssi] D-STAR header length %d\n", pn); }
        echo::onHeader(pl);
        dextra::onRfHeader(pl);
        const Heard& e = st.heard[0];
        Serial.printf("[dstar] RX header MY=%s/%s UR=%s RPT1=%s RPT2=%s\n", e.my, e.sfx, e.ur, e.rpt1, e.rpt2);
        char raw[42];                                  // raw header text (offsets 3..38 are the five callsign fields)
        for (int i = 0; i < 41; i++) raw[i] = (pl[i] >= 0x20 && pl[i] < 0x7F) ? (char)pl[i] : '.';
        raw[41] = 0;
        Serial.printf("[dstar]   raw flags=%02X %02X %02X  rpt2[3..10]|rpt1[11..18]|ur[19..26]|my[27..34]|sfx[35..38] = '%.8s'|'%.8s'|'%.8s'|'%.8s'|'%.4s'\n",
                      pl[0], pl[1], pl[2], raw + 3, raw + 11, raw + 19, raw + 27, raw + 35);
      }
      break;
    case CMD_DSTAR_DATA:
      if (calib::active()) { if (pn >= 12) calib::dstarFrame(pl); break; }
      if (dstarInCall) { st.dstarData++; st.activityMs = millis(); st.activityMode = MODE_DSTAR; }   // frames with no header before them are noise, not voice
      if (pn >= 12) { echo::onData(pl); dextra::onRfData(pl); }
      if (pn >= 14) noteRssi(pl + 12);
      { static int lg = 0; if (lg++ < 3) Serial.printf("[rssi] D-STAR data length %d\n", pn); }
      if (st.heardCount && st.heard[0].isRf() && st.heard[0].mode == MODE_DSTAR) st.heard[0].frames++;
      break;
    case CMD_DSTAR_EOT:
      st.dstarEot++; st.activityMs = millis(); dstarInCall = false;
      echo::onEot();
      dextra::onRfEnd();
      Serial.printf("[dstar] RX end, %u voice frames\n", st.heardCount ? st.heard[0].frames : 0);
      break;
    case CMD_DSTAR_LOST:
      if (dstarInCall) { st.dstarLost++; st.activityMs = millis(); } else st.dstarNoise++;      // a real call lost, or a header-less false lock timing out
      echo::onLost();
      dextra::onRfEnd();
      Serial.println(dstarInCall ? "[dstar] RX lost" : "[dstar] RX noise lock timed out (no header)");
      dstarInCall = false;
      break;
    case CMD_DMR_DATA1: case CMD_DMR_DATA2:
      st.dmrData++; st.activityMs = millis(); st.activityMode = MODE_DMR;
      if (cmd == CMD_DMR_DATA2) st.dmrSlot2++;
      dmrCapture(pl, pn);
      if (pn >= 36) noteRssi(pl + 34);
      if (calib::active()) { if (cmd == CMD_DMR_DATA2 && pn >= 34) calib::dmrFrame(pl); break; }     // offset calibration: only counted
      if (cmd == CMD_DMR_DATA2 && pn >= 34) {
        static uint32_t lastDmrMs = 0, txFrames = 0; static bool haveLc = false;
        uint32_t nowMs = millis();
        if (nowMs - lastDmrMs > 1000) { dmrlc::reset(); haveLc = false; txFrames = 0; }          // a new transmission
        txFrames++;
        lastDmrMs = nowMs;
        dmrlc::Lc lc;
        if (!haveLc && dmrlc::feed(pl, lc)) {
          haveLc = true; dmrvoice::onRfLc(lc); pushHeardDmr(lc); st.heard[0].frames = txFrames;                  // count from the start of the call
          Serial.printf("[dmr] RX %s call from %lu to %s %lu (FID %u)\n", lc.group ? "group" : "private", (unsigned long)lc.src, lc.group ? "TG" : "ID", (unsigned long)lc.dst, lc.fid);
        }
        else if (haveLc && st.heardCount && st.heard[0].isRf() && st.heard[0].mode == MODE_DMR) st.heard[0].frames = txFrames;
      }
      if (cmd == CMD_DMR_DATA2 && pn >= 34) dmrvoice::onRfFrame(pl);      // radio -> network (after the LC decode above)
      if (st.dmrData == 1 || (st.dmrData % 50) == 0) Serial.printf("[dmr] RX slot %d frames=%lu len=%d\n", cmd == CMD_DMR_DATA2 ? 2 : 1, (unsigned long)st.dmrData, pn);
      break;
    case CMD_DMR_LOST1: case CMD_DMR_LOST2:
      st.dmrLost++; st.activityMs = millis(); dmrvoice::onRfLost(); Serial.println("[dmr] RX lost");
      break;
    case CMD_DMR_START: case CMD_DMR_ABORT:
      Serial.printf("[dmr] %s\n", cmd == CMD_DMR_START ? "start" : "abort");
      break;
    case CMD_YSF_DATA:
      st.ysfData++; st.activityMs = millis(); st.activityMode = MODE_YSF;
      if (pn >= 121 && memcmp(pl + 1, YSF_SYNC, 5) == 0) st.ysfSync++;       // 1-byte tag, then the 120-byte frame that starts with the sync word
      if (st.ysfData <= 3) { char hx[80]; int o = 0; for (int i = 0; i < 16 && i < pn; i++) o += snprintf(hx + o, sizeof hx - o, "%02X ", pl[i]); Serial.printf("[ysf] frame %lu len %d first bytes: %s\n", (unsigned long)st.ysfData, pn, hx); }
      // the modem sends a 1-byte tag, then the 120-byte frame (sync, FICH, payload), then 2 extra bytes
      if (pn >= 123) noteRssi(pl + pn - 2);
      if (pn >= 120) {
        const int k = (pn >= 121) ? 1 : 0; sweepFrame(pl + k);
        if (calib::active()) calib::ysfFrame(pl + k); else ysfnet::onRfFrame(pl + k);     // offset calibration: only counted
      }
      if (st.ysfData == 1 || (st.ysfData % 50) == 0) Serial.printf("[ysf] RX frames=%lu sync=%lu len=%d\n", (unsigned long)st.ysfData, (unsigned long)st.ysfSync, pn);
      break;
    case CMD_YSF_LOST:
      st.ysfLost++; st.activityMs = millis(); ysfnet::onRfLost();
      Serial.println("[ysf] RX lost");
      break;
    case CMD_P25_HDR: case CMD_P25_LDU: case CMD_P25_LOST:
    case CMD_NXDN_DATA: case CMD_NXDN_LOST:
    case CMD_M17_LINK_SETUP: case CMD_M17_STREAM: case CMD_M17_EOT: case CMD_M17_LOST:
      handleDv(cmd, pl, pn);
      break;
    case CMD_RSSI_DATA:
      if (pn >= 2) st.rssiRaw = (pl[0] << 8) | pl[1];
      break;
    default:
      if (cmd >= 0xF1 && cmd <= 0xF5) {
        int n = pn < (int)sizeof st.debug - 1 ? pn : (int)sizeof st.debug - 1;
        memcpy(st.debug, pl, n); st.debug[n] = 0;
        Serial.printf("[modem] debug: %s\n", st.debug);
      } else {
        Serial.printf("[modem] frame cmd=0x%02X len=%d\n", cmd, len);
      }
  }
}

void poll() {
  uint32_t now = millis();
  if (idx > 0 && now - lastByteMs > 100) { idx = 0; st.resyncs++; }   // resync after a gap
  while (S.available()) {
    uint8_t b = S.read();
    st.rxBytes++;
    lastByteMs = millis();
    if (idx == 0) {
      if (b != 0xE0) { st.junk++; continue; }
      buf[idx++] = b;
    } else if (idx == 1) {
      if (b < 3) { idx = 0; st.junk++; continue; }
      buf[idx++] = b; expectLen = b;
    } else {
      buf[idx++] = b;
      if (idx >= expectLen) { handle(buf, expectLen); idx = 0; }
    }
  }
}

}  // namespace mmdvm
