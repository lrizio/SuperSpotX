#include "../devname.h"
#include "ysf_net.h"
#include <WiFi.h>
#include <WiFiUdp.h>
#include <Preferences.h>
#include "config.h"
#include "../hostdb.h"
#include <esp_heap_caps.h>
#include "../dstar/echo.h"
#include "../modem/mmdvm.h"
#include "../calib.h"
#include "../net/wifi_mgr.h"
#include "logtee.h"            // LAST include: from here on Serial is the logging tee (browser log viewer)

namespace ysfnet {

static const uint32_t YSF_POLL_MS = 5000, FCS_POLL_MS = 800, LINK_TIMEOUT_MS = 2500, DEAD_MS = 30000, RETRY_MS = 15000;
static const uint32_t PREBUFFER_FRAMES = 3, PREBUFFER_MS = 300, STREAM_GAP_MS = 1000, TX_CAP_MS = 300000UL;
static const int RING = 40;

static Preferences prefs;
static WiFiUDP udp;
static bool udpOpen = false;
static St st = St::OFF;
static bool isWanted = false, isFcs = false;
static uint32_t ysfId = 0;
static int fcsNum = 0, fcsRoom = 1;
static char tgt[40] = "", msg[80] = "no reflector selected", txNote[48] = "";
static uint32_t txNoteMs = 0;                       // a "not transmitted" note is shown for 30 s, then forgotten
static IPAddress refIp;
static uint16_t refPort = 42000;
static bool custom = false;                       // YSF target typed as an IP address (not from the list)
static IPAddress customIp; static uint16_t customPort = 42000;
static uint32_t stepAt = 0, nextPoll = 0, lastRx = 0, retryAt = 0;
static int tries = 0;
static NetCall call;

// RF -> reflector
static bool     rfActive = false;
static uint8_t  rfN = 0, rfLast[120];
static uint32_t lastRfMs = 0, rfSent = 0, rfErr = 0;

// reflector -> RF
enum class Tx : uint8_t { IDLE, BUFFERING, TX, TAIL };
static Tx       tx = Tx::IDLE;
static uint8_t  (*ring)[120] = nullptr;                       // 40 frames x 120 bytes = 4.8 KB: PSRAM
static void ensureRing() {
  if (!ring) { ring = (uint8_t(*)[120])heap_caps_malloc(RING * 120, MALLOC_CAP_SPIRAM); if (!ring) ring = (uint8_t(*)[120])malloc(RING * 120); }
}
static int      rHead = 0, rCount = 0, netN = -1, space = 0;
static bool     netEnded = false;
static uint32_t hdrMs = 0, lastNetMs = 0, txStartMs = 0, tailMs = 0, doneMs = 0, lastSeq = 0;

St state() { return st; }
const char* message() { return msg; }
const char* target() { return tgt; }
bool wanted() { return isWanted; }
bool linked() { return st == St::LINKED; }
const char* protoName() { return isFcs ? "FCS" : "YSF"; }
const NetCall& lastCall() { return call; }
IPAddress hostIp() { return st == St::LINKED ? refIp : IPAddress(0, 0, 0, 0); }
const char* lastTxNote() { return txNote; }

static const char* roomBuf() { static char b[12]; if (isFcs) snprintf(b, sizeof b, "ROOM: %02d", fcsRoom); else snprintf(b, sizeof b, "-"); return b; }
const char* roomLabel() { return roomBuf(); }

static const YsfHost* findYsf(uint32_t id) {
  int cnt = 0; const YsfHost* T = hostdb::ysf(cnt);
  int lo = 0, hi = cnt - 1;
  while (lo <= hi) { int m = (lo + hi) / 2; if (T[m].id == id) return &T[m]; if (T[m].id < id) lo = m + 1; else hi = m - 1; }
  return nullptr;
}

static void ownCall10(char* out) { memset(out, ' ', 10); int n = strlen(devname::ownCall()); if (n > 10) n = 10; memcpy(out, devname::ownCall(), n); }

static void fcsName8(char* out) { snprintf(out, 9, "FCS%03d%02d", fcsNum, fcsRoom); }

static void refreshTarget() {
  if (custom && !isFcs) { snprintf(tgt, sizeof tgt, "%s:%u", customIp.toString().c_str(), (unsigned)customPort); return; }
  if (isFcs) { if (fcsNum) snprintf(tgt, sizeof tgt, "FCS%03d-%02d", fcsNum, fcsRoom); else tgt[0] = 0; }
  else { const YsfHost* h = ysfId ? findYsf(ysfId) : nullptr; if (h) snprintf(tgt, sizeof tgt, "%05lu %s", (unsigned long)ysfId, h->name); else tgt[0] = 0; }
}

// ── recents ──
static char recents[8][8];
static int  nRecents = 0;
static void currentCode(char* out) { if (isFcs) snprintf(out, 8, "F%03d%02d", fcsNum, fcsRoom); else snprintf(out, 8, "Y%05lu", (unsigned long)ysfId); }
static void saveRecents() { String s; for (int i = 0; i < nRecents; i++) { if (i) s += ","; s += String(recents[i]); } prefs.putString("recent", s); }
static void addRecent() {
  char e[8]; currentCode(e);
  int at = -1; for (int i = 0; i < nRecents; i++) if (strcmp(recents[i], e) == 0) at = i;
  if (at < 0) { if (nRecents < 8) nRecents++; at = nRecents - 1; }
  for (int i = at; i > 0; i--) strlcpy(recents[i], recents[i - 1], sizeof recents[i]);
  strlcpy(recents[0], e, sizeof recents[0]);
  saveRecents();
}
int recentCount() { return nRecents; }
const char* recentCode(int i) { return (i >= 0 && i < nRecents) ? recents[i] : ""; }
const char* recentLabel(int i) {
  static char b[40];
  if (i < 0 || i >= nRecents) return "";
  const char* r = recents[i];
  if (r[0] == 'F') snprintf(b, sizeof b, "FCS%.3s-%.2s", r + 1, r + 4);
  else { const YsfHost* h = findYsf(strtoul(r + 1, nullptr, 10)); snprintf(b, sizeof b, "%s %s", r + 1, h ? h->name : "?"); }
  return b;
}

static void saveSel() { prefs.putBool("fcs", isFcs); prefs.putUInt("id", ysfId); prefs.putInt("num", fcsNum); prefs.putInt("room", fcsRoom); }

// YSF reflector by address: "1.2.3.4" or "1.2.3.4:42000" (FCS rooms are always fcsNNN.xreflector.net, so FCS has no address form)
static bool selectAddress(const char* text) {
  if (isFcs) { snprintf(msg, sizeof msg, "an address works for YSF, not FCS"); return false; }
  String s = text; s.trim(); long pt = 42000; const int c = s.indexOf(':');
  if (c > 0) { pt = s.substring(c + 1).toInt(); s = s.substring(0, c); if (pt < 1 || pt > 65535) { snprintf(msg, sizeof msg, "port must be 1 to 65535"); return false; } }
  IPAddress ip;
  if (!ip.fromString(s.c_str()) || ip == IPAddress(0, 0, 0, 0)) { snprintf(msg, sizeof msg, "not an IP address: %.30s", s.c_str()); return false; }
  custom = true; customIp = ip; customPort = (uint16_t)pt;
  prefs.putString("cust", ip.toString() + ":" + String((unsigned)pt));
  refreshTarget();
  if (!isWanted) snprintf(msg, sizeof msg, "selected %s - press LINK", tgt);
  return true;
}

bool selectText(const char* text) {
  if (text && strchr(text, '.')) return selectAddress(text);
  if (custom) { custom = false; prefs.remove("cust"); }
  char d[8]; int n = 0;
  for (const char* p = text; *p && n < 7; p++) if (isdigit((unsigned char)*p)) d[n++] = *p;
  d[n] = 0;
  if (!n) { snprintf(msg, sizeof msg, "type the reflector number"); return false; }
  if (isFcs) {
    int num, room = fcsRoom;
    if (n <= 3) num = atoi(d); else { char a[4] = { d[0], d[1], d[2], 0 }; num = atoi(a); room = atoi(d + 3); if (room < 1) room = 1; }
    if (num < 1) { snprintf(msg, sizeof msg, "type the FCS number, e.g. 1 or 001-05"); return false; }
    fcsNum = num; fcsRoom = room > 99 ? 99 : room;
  } else {
    uint32_t id = strtoul(d, nullptr, 10);
    if (!findYsf(id)) { snprintf(msg, sizeof msg, "%05lu is not in the YSF list", (unsigned long)id); return false; }
    ysfId = id;
  }
  refreshTarget(); saveSel();
  if (!isWanted) snprintf(msg, sizeof msg, "selected %s - press LINK", tgt);
  return true;
}

bool pick(const char* code) {
  if (!code || strlen(code) < 6) return false;
  if (custom) { custom = false; prefs.remove("cust"); }
  if (code[0] == 'F') { isFcs = true; fcsNum = atoi(String(code).substring(1, 4).c_str()); fcsRoom = atoi(code + 4); }
  else { isFcs = false; ysfId = strtoul(code + 1, nullptr, 10); }
  refreshTarget(); saveSel();
  if (!isWanted) snprintf(msg, sizeof msg, "selected %s - press LINK", tgt);
  return true;
}

void setProto(bool fcs) { if (isFcs != fcs) { isFcs = fcs; refreshTarget(); saveSel(); } }
void cycleProto() {
  isFcs = !isFcs; refreshTarget(); saveSel();
  if (!tgt[0]) snprintf(msg, sizeof msg, "%s: type a reflector number", protoName()); else if (!isWanted) snprintf(msg, sizeof msg, "selected %s - press LINK", tgt);
}
void cycleRoom() {
  if (!isFcs) { snprintf(msg, sizeof msg, "rooms are for FCS only"); return; }
  fcsRoom = fcsRoom % 99 + 1; refreshTarget(); saveSel();
  if (!isWanted) snprintf(msg, sizeof msg, "selected %s - press LINK", tgt);
}

void begin() {
  prefs.begin("ysfnet", false);
  isFcs = prefs.getBool("fcs", false); ysfId = prefs.getUInt("id", 0); fcsNum = prefs.getInt("num", 0); fcsRoom = prefs.getInt("room", 1);
  if (fcsRoom < 1 || fcsRoom > 99) fcsRoom = 1;
  { String cu = prefs.getString("cust", ""); const int cc = cu.indexOf(':'); const long pt = cc > 0 ? cu.substring(cc + 1).toInt() : 0;
    if (cc > 0 && pt > 0 && pt <= 65535 && customIp.fromString(cu.substring(0, cc).c_str())) { custom = true; customPort = (uint16_t)pt; } }
  refreshTarget();
  if (tgt[0]) snprintf(msg, sizeof msg, "not linked (%s)", tgt);
  if (tgt[0] && prefs.getBool("auto", false)) { isWanted = true; st = St::WAIT_WIFI; snprintf(msg, sizeof msg, "re-linking to %s", tgt); }
  String r = prefs.getString("recent", ""); int start = 0;
  while (start < (int)r.length() && nRecents < 8) {
    int comma = r.indexOf(',', start); if (comma < 0) comma = r.length();
    String e = r.substring(start, comma); if (e.length() >= 6) strlcpy(recents[nRecents++], e.c_str(), sizeof recents[0]);
    start = comma + 1;
  }
}

// ── packets ──
static void sendRaw(const uint8_t* p, int n) { udp.beginPacket(refIp, refPort); udp.write(p, n); udp.endPacket(); }
static void sendPoll() {
  if (!isFcs) { uint8_t p[14]; memcpy(p, "YSFP", 4); ownCall10((char*)p + 4); sendRaw(p, 14); }
  else {
    uint8_t p[25]; memset(p, 0, sizeof p); memcpy(p, "PING", 4); memset(p + 4, ' ', 6);
    int n = strlen(devname::ownCall()); if (n > 6) n = 6; memcpy(p + 4, devname::ownCall(), n);
    char nm[9]; fcsName8(nm); memcpy(p + 10, nm, 8);
    sendRaw(p, 25);
  }
}
static void sendFcsInfo() {
  char b[101]; memset(b, ' ', 100); b[100] = 0;
  const mmdvm::RfConfig& c = mmdvm::config();
  char t[48]; snprintf(t, sizeof t, "%9lu%9lu%-6.6s%-12.12s%7lu", (unsigned long)c.rxHz, (unsigned long)c.txHz, devname::station().loc, "SuperSpot", (unsigned long)devname::ownId());
  memcpy(b, t, strlen(t) < 100 ? strlen(t) : 100);
  sendRaw((const uint8_t*)b, 100);
}
static void sendUnlink() {
  if (!isFcs) { uint8_t p[14]; memcpy(p, "YSFU", 4); ownCall10((char*)p + 4); sendRaw(p, 14); sendRaw(p, 14); }
  else { static const uint8_t c[11] = { 'C','L','O','S','E',' ',' ',' ',' ',' ',' ' }; sendRaw(c, 11); sendRaw(c, 11); }
}

static void closeSocket() { if (udpOpen) { udp.stop(); udpOpen = false; } }
static void toIdle() { if (tx != Tx::IDLE) doneMs = millis(); tx = Tx::IDLE; rCount = 0; netEnded = false; netN = -1; }
static void endNetTx(const char* why) {
  if (tx != Tx::IDLE) Serial.printf("[ysfnet] reflector call ended on RF (%s)\n", why);
  toIdle();
}

bool link() {
  refreshTarget();
  if (!tgt[0]) { snprintf(msg, sizeof msg, "pick a reflector first"); return false; }
  if (isWanted) unlink();
  if (!isFcs && custom) { refIp = customIp; refPort = customPort; }
  else if (!isFcs) {
    const YsfHost* h = findYsf(ysfId); if (!h || !refIp.fromString(h->ip)) { snprintf(msg, sizeof msg, "reflector not found"); return false; }
    refPort = h->port;
  } else {
    char host[40]; snprintf(host, sizeof host, "fcs%03d.xreflector.net", fcsNum);
    if (!wifimgr::connected()) { snprintf(msg, sizeof msg, "connect Wi-Fi first"); return false; }
    if (!WiFi.hostByName(host, refIp) || refIp == IPAddress(0, 0, 0, 0)) { snprintf(msg, sizeof msg, "cannot resolve %s", host); Serial.printf("[ysfnet] %s\n", msg); return false; }
    refPort = 62500;
  }
  if (!(custom && !isFcs)) addRecent();             // a typed address is remembered as the selected target, not in the recent list
  prefs.putBool("auto", true);
  isWanted = true; st = St::WAIT_WIFI; retryAt = 0; tries = 0;
  snprintf(msg, sizeof msg, "linking to %s", tgt);
  Serial.printf("[ysfnet] link requested: %s %s -> %s:%u\n", protoName(), tgt, refIp.toString().c_str(), refPort);
  return true;
}

bool linkManual(const char* ip, uint16_t port) {
  if (isWanted) unlink();
  if (!refIp.fromString(ip)) return false;
  isFcs = false; refPort = port; strlcpy(tgt, "TEST reflector", sizeof tgt);
  isWanted = true; st = St::WAIT_WIFI; retryAt = 0; tries = 0; snprintf(msg, sizeof msg, "linking to %s", ip);
  Serial.printf("[ysfnet] manual link: %s:%u\n", ip, port);
  return true;
}

void unlink() {
  endNetTx("unlinked");
  if (udpOpen && (st == St::LINKED || st == St::LINKING)) sendUnlink();
  closeSocket(); isWanted = false; st = St::OFF; prefs.putBool("auto", false);
  snprintf(msg, sizeof msg, "not linked%s%s", tgt[0] ? " " : "", tgt[0] ? tgt : "");
  Serial.println("[ysfnet] unlinked");
}

static void startSession() {
  if (!refIp) {                                                       // after a reboot: resolve the saved target again
    if (!isFcs && custom) { refIp = customIp; refPort = customPort; }
    else if (!isFcs) { const YsfHost* h = findYsf(ysfId); if (h) { refIp.fromString(h->ip); refPort = h->port; } }
    else { char host[40]; snprintf(host, sizeof host, "fcs%03d.xreflector.net", fcsNum); WiFi.hostByName(host, refIp); refPort = 62500; }
    if (!refIp) { snprintf(msg, sizeof msg, "cannot find the reflector address"); retryAt = millis() + RETRY_MS; return; }
  }
  closeSocket(); udp.begin(isFcs ? 62500 : 42000); udpOpen = true;
  tries = 0; st = St::LINKING; stepAt = millis(); lastRx = millis(); nextPoll = millis() + (isFcs ? FCS_POLL_MS : YSF_POLL_MS);
  snprintf(msg, sizeof msg, "linking to %s", tgt);
  sendPoll();
  Serial.printf("[ysfnet] %s poll sent to %s:%u\n", protoName(), refIp.toString().c_str(), refPort);
}

static void fail(const char* why) {
  Serial.printf("[ysfnet] %s\n", why);
  snprintf(msg, sizeof msg, "%s", why);
  endNetTx("link lost"); closeSocket(); st = St::FAILED; retryAt = millis() + RETRY_MS;
}

static void linkedUp(uint32_t now) {
  st = St::LINKED; lastRx = now; nextPoll = now + (isFcs ? FCS_POLL_MS : YSF_POLL_MS);
  snprintf(msg, sizeof msg, "linked to %s", tgt);
  Serial.printf("[ysfnet] LINKED to %s (%s)\n", tgt, protoName());
  if (isFcs) sendFcsInfo();
}

static const char* txBlock() {
  const mmdvm::RfConfig& c = mmdvm::config();
  if (!c.ysf || c.dmr) return "modem not in YSF mode";
  if (echo::busy()) return "echo busy";
  if (mmdvm::info().cfg != mmdvm::CfgState::DONE) return "modem not configured";
  if ((mmdvm::statusFlags() & 1) || millis() - mmdvm::info().activityMs < 400) return "modem busy (RF activity)";
  return "";
}

static void onNetFrame(const uint8_t* f120, uint8_t nb, const char* src, uint32_t now) {
  ensureRing(); if (!ring) return;
  const bool end = nb & 1; const int n = nb >> 1;
  if (tx == Tx::IDLE) {
    if (end || now - doneMs < 700 || calib::active()) return;          // no transmitting while calibrating
    memset(&call, 0, sizeof call);
    if (src) { memcpy(call.src, src, 10); call.src[10] = 0; for (int i = 9; i >= 0 && call.src[i] == ' '; i--) call.src[i] = 0; } else strlcpy(call.src, protoName(), sizeof call.src);
    call.startMs = call.lastMs = now; rCount = 0; rHead = 0; netEnded = false; netN = -1; hdrMs = now; lastNetMs = now;
    tx = Tx::BUFFERING;
    mmdvm::pushHeardNet(mmdvm::MODE_YSF, call.src, "", "ALL", tgt, "REF");
    Serial.printf("[ysfnet] reflector call from %s\n", call.src);
  } else if (n == netN && !end) return;                                // duplicate frame
  netN = n; lastNetMs = now; call.lastMs = now; call.frames++; mmdvm::updateHeardNet(call.frames);
  if (rCount < RING) { memcpy(ring[(rHead + rCount) % RING], f120, 120); rCount++; }
  if (end) netEnded = true;
}

static void handlePacket(const uint8_t* p, int n, uint32_t now) {
  lastRx = now;
  if (!isFcs) {
    if (n >= 4 && memcmp(p, "YSFP", 4) == 0) { if (st == St::LINKING) linkedUp(now); return; }
    if (st != St::LINKED) return;
    if (n == 155 && memcmp(p, "YSFD", 4) == 0) onNetFrame(p + 35, p[34], (const char*)p + 14, now);
  } else {
    if ((n == 7 || n == 10) && st == St::LINKING) { linkedUp(now); return; }
    if (st != St::LINKED) return;
    if (n == 130) onNetFrame(p, p[120], nullptr, now);
  }
}

static void serviceTx(uint32_t now) {
  switch (tx) {
    case Tx::IDLE: break;
    case Tx::BUFFERING:
      if (rCount >= (int)PREBUFFER_FRAMES || (int32_t)(now - hdrMs) >= (int32_t)PREBUFFER_MS) {
        const char* why = txBlock();
        if (why[0]) { snprintf(txNote, sizeof txNote, "%s", why); txNoteMs = millis(); Serial.printf("[ysfnet] reflector call NOT transmitted: %s\n", why); call.txed = false; toIdle(); break; }
        txNote[0] = 0; call.txed = true;
        space = mmdvm::ysfSpace(); lastSeq = mmdvm::statusSeq(); txStartMs = now; tx = Tx::TX;
        Serial.printf("[ysfnet] TX to RF starting (%d frames buffered, modem space %d)\n", rCount, space);
      }
      break;
    case Tx::TX:
      if (now - txStartMs > TX_CAP_MS) { endNetTx("5 min cap"); break; }
      if (mmdvm::statusSeq() != lastSeq) { lastSeq = mmdvm::statusSeq(); space = mmdvm::ysfSpace(); }
      while (space > 0 && rCount > 0) { mmdvm::sendYsfData(ring[rHead]); rHead = (rHead + 1) % RING; rCount--; space--; }
      if (rCount == 0 && (netEnded || (int32_t)(now - lastNetMs) > (int32_t)STREAM_GAP_MS)) {
        tx = Tx::TAIL; tailMs = now;
        Serial.printf("[ysfnet] reflector call finished (%lu frames)\n", (unsigned long)call.frames);
      }
      break;
    case Tx::TAIL:
      if ((now - tailMs > 1000 && !(mmdvm::statusFlags() & 1)) || now - tailMs > 6000) toIdle();
      break;
  }
}

static void sendRfFrame(const uint8_t* f120, bool end) {
  const uint8_t nb = (uint8_t)((rfN << 1) | (end ? 1 : 0));
  if (!isFcs) {
    uint8_t p[155]; memcpy(p, "YSFD", 4); ownCall10((char*)p + 4); ownCall10((char*)p + 14); memcpy(p + 24, "ALL       ", 10);
    p[34] = nb; memcpy(p + 35, f120, 120); sendRaw(p, 155);
  } else {
    uint8_t p[130]; memset(p, ' ', sizeof p); memcpy(p, f120, 120); p[120] = nb; char nm[9]; fcsName8(nm); memcpy(p + 121, nm, 8); sendRaw(p, 130);
  }
}

void onRfFrame(const uint8_t* f) {
  if (st != St::LINKED || !mmdvm::config().ysf || mmdvm::config().dmr) { static uint32_t lastWarn = 0; if (millis() - lastWarn > 3000) { lastWarn = millis(); Serial.printf("[ysfnet] RF frame NOT forwarded: state %d ysf %d dmr %d\n", (int)st, mmdvm::config().ysf, mmdvm::config().dmr); } return; }
  if (tx != Tx::IDLE) return;                                          // we are transmitting a reflector call: half duplex
  if (!rfActive) { rfActive = true; rfN = 0; rfSent = 0; rfErr = 0; Serial.println("[ysfnet] RF call started, forwarding frames to the reflector"); }
  memcpy(rfLast, f, 120); lastRfMs = millis();
  { static const uint8_t SY[5] = { 0xD4, 0x71, 0xC9, 0x63, 0x4D }; for (int i = 0; i < 5; i++) rfErr += __builtin_popcount(f[i] ^ SY[i]); }
  sendRfFrame(f, false); rfSent++;
  rfN = (rfN + 1) & 0x7F;
}
static void endRf() { if (!rfActive) return; rfActive = false; sendRfFrame(rfLast, true); Serial.printf("[ysfnet] RF call ended, %lu frames sent to the reflector, %.2f sync bit errors per frame\n", (unsigned long)rfSent, rfSent ? (double)rfErr / rfSent : 0.0); }
void onRfLost() { endRf(); }

void service(uint32_t now) {
  if (txNote[0] && now - txNoteMs > 30000) txNote[0] = 0;
  if (!isWanted) return;
  if (!wifimgr::connected()) {
    if (st != St::WAIT_WIFI) { endNetTx("Wi-Fi lost"); closeSocket(); st = St::WAIT_WIFI; snprintf(msg, sizeof msg, "waiting for Wi-Fi"); }
    return;
  }
  if (st == St::WAIT_WIFI || (st == St::FAILED && (int32_t)(now - retryAt) >= 0)) { if ((int32_t)(now - retryAt) >= 0) startSession(); return; }
  if (st == St::FAILED || st == St::OFF) return;
  int n;
  while ((n = udp.parsePacket()) > 0) {
    uint8_t buf[200]; int len = udp.read(buf, sizeof buf);
    if (len > 0 && udp.remoteIP() == refIp) handlePacket(buf, len, now);
    if (!isWanted || st == St::FAILED) return;
  }
  if (st == St::LINKING) {
    if (now - stepAt > LINK_TIMEOUT_MS) { if (++tries >= 4) { fail("no answer from the reflector"); return; } stepAt = now; sendPoll(); }
  } else if (st == St::LINKED) {
    if ((int32_t)(now - nextPoll) >= 0) { sendPoll(); nextPoll = now + (isFcs ? FCS_POLL_MS : YSF_POLL_MS); }
    if (now - lastRx > DEAD_MS) { fail("lost the reflector (no answers)"); return; }
    if (rfActive && (int32_t)(now - lastRfMs) > 700) endRf();
    serviceTx(now);
  }
}

static bool containsNoCase(const char* hay, const char* needle) {
  if (!*needle) return true;
  for (const char* h = hay; *h; h++) { const char* a = h; const char* b = needle; while (*a && *b && toupper((unsigned char)*a) == toupper((unsigned char)*b)) { a++; b++; } if (!*b) return true; }
  return false;
}
String searchJson(const char* q, int maxn) {
  String out = "["; int n = 0;
  int cnt = 0; const YsfHost* T = hostdb::ysf(cnt);
  for (int i = 0; i < cnt && n < maxn; i++) {
    char id[8]; snprintf(id, sizeof id, "%05lu", (unsigned long)T[i].id);
    if (!(containsNoCase(T[i].name, q) || strncmp(id, q, strlen(q)) == 0 || containsNoCase(id, q))) continue;
    if (n++) out += ",";
    out += "{\"id\":\""; out += id; out += "\",\"n\":\""; out += T[i].name; out += "\"}";
  }
  return out + "]";
}

}  // namespace ysfnet
