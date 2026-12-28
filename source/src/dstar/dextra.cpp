#include "../devname.h"
#include "dextra.h"
#include <WiFi.h>
#include <WiFiUdp.h>
#include <WiFiClient.h>
#include <Preferences.h>
#include "config.h"
#include "../hostdb.h"
#include "echo.h"
#include "../modem/mmdvm.h"
#include "../calib.h"
#include "../net/wifi_mgr.h"
#include "logtee.h"            // LAST include: from here on Serial is the logging tee (browser log viewer)

namespace dextra {

enum class Proto : uint8_t { XRF, DCS, REF };           // DExtra, DCS, DPlus

static const uint32_t POLL_MS = 3000, LINK_TIMEOUT_MS = 2500, DEAD_MS = 30000, RETRY_MS = 15000;
static const uint32_t PREBUFFER_MS = 220, STREAM_GAP_MS = 2000, TX_CAP_MS = 180000UL;
static const int RING = 128;

static Preferences prefs;
static WiFiUDP udp;
static bool udpOpen = false;
static St st = St::OFF;
static bool isWanted = false;
static char refName[8] = "", tgt[12] = "", msg[80] = "no reflector selected";
static char refMod = 'D';
static Proto proto = Proto::XRF;
static uint8_t prefProto = 0;                            // what a bare number means: 0 XRF, 1 DCS, 2 REF
static IPAddress refIp;
static bool custom = false;                               // the target is a typed IP address (name "XRF-IP" / "DCS-IP" / "REF-IP"), not a list entry
static uint16_t customPort = 0;
static uint32_t stepAt = 0, nextPoll = 0, lastRx = 0, retryAt = 0;
static int tries = 0, step = 0;                          // step: DPlus only (0 auth, 1 connect echo, 2 login)
static RefCall call;
static char txNote[48] = "";
static uint32_t txNoteMs = 0;                       // a "not transmitted" note is shown for 30 s, then forgotten
static volatile int authState = 0;                       // DPlus registration task: 0 idle, 1 running, 2 done, 3 failed

// RF -> reflector state
static bool     rfActive = false, rfCmd = false;
static uint16_t rfStream = 0;
static uint8_t  rfSeq = 0, rfHdr[41];
static uint32_t rfCount = 0;

// reflector -> RF state
enum class Tx : uint8_t { IDLE, BUFFERING, TX, TAIL };
static Tx       tx = Tx::IDLE;
static uint16_t netStream = 0, doneStream = 0;
static uint8_t  netHdr[41];
static uint8_t  ring[RING][12];
static int      rHead = 0, rCount = 0;
static bool     netEnded = false;
static uint32_t hdrMs = 0, lastNetMs = 0, txStartMs = 0, tailMs = 0, lastSeq = 0, doneMs = 0;
static int      space = 0;
static uint32_t nak0 = 0;

St state() { return st; }
const char* message() { return msg; }
const char* target() { return tgt; }
const char* name() { return refName; }
char module() { return refMod; }
bool linked() { return st == St::LINKED; }
bool wanted() { return isWanted; }
const RefCall& lastCall() { return call; }
IPAddress hostIp() { return st == St::LINKED ? refIp : IPAddress(0, 0, 0, 0); }
const char* lastTxNote() { return txNote; }
const char* protoPrefix() { return prefProto == 1 ? "DCS" : prefProto == 2 ? "REF" : "XRF"; }

static Proto protoOf(const char* n) {
  if (!strncmp(n, "REF", 3)) return Proto::REF;
  if (!strncmp(n, "DCS", 3) || !strncmp(n, "XLX", 3)) return Proto::DCS;
  return Proto::XRF;
}
static uint16_t portOf(Proto p) { return p == Proto::XRF ? 30001 : p == Proto::DCS ? 30051 : 20001; }
static uint16_t curPort() { return custom && customPort ? customPort : portOf(proto); }
static const char* protoText(Proto p) { return p == Proto::XRF ? "DExtra" : p == Proto::DCS ? "DCS" : "DPlus"; }

static bool lookupHost(const char* n, IPAddress& ip) {
  Proto p = protoOf(n); int cnt = 0;
  const DextraHost* t = hostdb::dextra(p == Proto::DCS ? hostdb::DCS : p == Proto::REF ? hostdb::REF : hostdb::XRF, cnt);
  for (int i = 0; i < cnt; i++) if (strcmp(t[i].name, n) == 0) return ip.fromString(t[i].ip);
  return false;
}

static void ownCall(char* out8) {                            // our callsign padded to 8 with spaces
  memset(out8, ' ', 8);
  int n = strlen(devname::ownCall()); if (n > 7) n = 7;
  memcpy(out8, devname::ownCall(), n);
}

static uint16_t crc16(const uint8_t* p, int n) {
  uint16_t crc = 0xFFFF;
  for (int i = 0; i < n; i++) { crc ^= p[i]; for (int b = 0; b < 8; b++) crc = (crc & 1) ? (crc >> 1) ^ 0x8408 : (crc >> 1); }
  return (uint16_t)~crc;
}
static void setCrc(uint8_t* h) { uint16_t c = crc16(h, 39); h[39] = c & 0xFF; h[40] = c >> 8; }   // low byte first (verified on this modem)

static void sendRaw(const uint8_t* p, int n) { udp.beginPacket(refIp, curPort()); udp.write(p, n); udp.endPacket(); }

static void refCall7(char* out7) { memset(out7, ' ', 7); int n = strlen(refName); if (n > 7) n = 7; memcpy(out7, refName, n); }

// ── link / unlink / poll packets ──
static void sendLink() {
  if (proto == Proto::XRF) {
    uint8_t p[11]; ownCall((char*)p); p[8] = DSTAR_MODULE; p[9] = refMod; p[10] = 0; sendRaw(p, 11);
  } else if (proto == Proto::DCS) {
    uint8_t p[519]; memset(p, 0, sizeof p); ownCall((char*)p); p[8] = DSTAR_MODULE; p[9] = refMod;
    static const char html[] = "<table border='0' width='95%'><tr><td width='4%'><img border='0' src=''></td><td width='96%'><font size='2'><b>SuperSpot</b> D-STAR hotspot</font></td></tr></table>";
    memcpy(p + 11, html, sizeof html);
    sendRaw(p, 519);
  } else {
    if (step == 1) { static const uint8_t c1[5] = { 0x05, 0x00, 0x18, 0x00, 0x01 }; sendRaw(c1, 5); }
    else if (step == 2) {
      uint8_t p[28]; memset(p, 0, sizeof p); p[0] = 0x1C; p[1] = 0xC0; p[2] = 0x04; p[3] = 0x00;
      int n = strlen(devname::ownCall()); if (n > 8) n = 8; memcpy(p + 4, devname::ownCall(), n);
      memcpy(p + 20, "DV019999", 8);
      sendRaw(p, 28);
    }
  }
}
static void sendUnlink() {
  if (proto == Proto::REF) { static const uint8_t d[5] = { 0x05, 0x00, 0x18, 0x00, 0x00 }; sendRaw(d, 5); sendRaw(d, 5); return; }
  if (proto == Proto::XRF) { uint8_t p[11]; ownCall((char*)p); p[8] = DSTAR_MODULE; p[9] = ' '; p[10] = 0; sendRaw(p, 11); return; }
  uint8_t p[19]; memset(p, ' ', sizeof p); ownCall((char*)p); p[8] = DSTAR_MODULE; p[9] = ' '; p[10] = 0; refCall7((char*)p + 11); p[18] = refMod; sendRaw(p, 19);
}
static void sendPoll() {
  if (proto == Proto::XRF) { uint8_t p[9]; ownCall((char*)p); p[7] = DSTAR_MODULE; p[8] = 0; sendRaw(p, 9); }
  else if (proto == Proto::DCS) {
    uint8_t p[17]; ownCall((char*)p); p[7] = DSTAR_MODULE; refCall7((char*)p + 8); p[15] = refMod; p[16] = 0; sendRaw(p, 17);
  } else { static const uint8_t k[3] = { 0x03, 0x60, 0x00 }; sendRaw(k, 3); }
}

static void closeSocket() { if (udpOpen) { udp.stop(); udpOpen = false; } }

static void toIdle() { if (tx != Tx::IDLE) { doneStream = netStream; doneMs = millis(); } tx = Tx::IDLE; rCount = 0; netEnded = false; }
static void endNetTx(const char* why) {
  if (tx == Tx::TX || tx == Tx::TAIL) mmdvm::sendDStarEot();
  if (tx != Tx::IDLE) Serial.printf("[dextra] reflector call ended on RF (%s)\n", why);
  toIdle();
}

// ── recents / selection ──
static char recents[8][12];
static int  nRecents = 0;
static void saveRecents() {
  String s; for (int i = 0; i < nRecents; i++) { if (i) s += ","; s += String(recents[i]); }
  prefs.putString("recent", s);
}
static void addRecent() {                                    // newest first, no duplicates
  char e[12]; snprintf(e, sizeof e, "%s %c", refName, refMod);
  int at = -1; for (int i = 0; i < nRecents; i++) if (strcmp(recents[i], e) == 0) at = i;
  if (at < 0) { if (nRecents < 8) nRecents++; at = nRecents - 1; }
  for (int i = at; i > 0; i--) strlcpy(recents[i], recents[i - 1], sizeof recents[i]);
  strlcpy(recents[0], e, sizeof recents[0]);
  saveRecents();
}
int recentCount() { return nRecents; }
const char* recent(int i) { return (i >= 0 && i < nRecents) ? recents[i] : ""; }

bool select(const char* nm, char mod) {
  char up[8]; int i = 0; for (; nm[i] && i < 7; i++) up[i] = toupper((unsigned char)nm[i]); up[i] = 0;
  IPAddress ip;
  const bool keepCustom = custom && !strcmp(up, refName);                    // the typed-IP target selected again (module change, re-link)
  if (keepCustom) ip = refIp;
  else if (!lookupHost(up, ip)) { snprintf(msg, sizeof msg, "%s is not in the reflector list; or type an address, e.g. xrf@1.2.3.4 C", up); Serial.printf("[dextra] %s\n", msg); return false; }
  mod = toupper((unsigned char)mod); if (mod < 'A' || mod > 'Z') mod = 'A';
  strlcpy(refName, up, sizeof refName); refMod = mod; refIp = ip; proto = protoOf(refName);
  if (!keepCustom) { custom = false; customPort = 0; prefs.remove("cust"); }
  prefProto = proto == Proto::DCS ? 1 : proto == Proto::REF ? 2 : 0; prefs.putUChar("proto", prefProto);     // PROTO follows the selected reflector
  snprintf(tgt, sizeof tgt, "%s %c", refName, refMod);
  prefs.putString("name", refName); prefs.putString("mod", String(refMod));
  if (!isWanted) snprintf(msg, sizeof msg, "selected %s (%s) - press LINK", tgt, protoText(proto));
  return true;
}

// A typed address: "[xrf|dcs|ref@]1.2.3.4[:port] [module]" (protocol defaults to the PROTO choice, port to the protocol's usual one).
static bool selectAddress(const char* text) {
  String s = text; s.trim();
  Proto p = prefProto == 1 ? Proto::DCS : prefProto == 2 ? Proto::REF : Proto::XRF;
  const int at = s.indexOf('@');
  if (at > 0) {
    String w = s.substring(0, at); w.trim(); w.toUpperCase(); s = s.substring(at + 1); s.trim();
    if (w == "XRF" || w == "DEXTRA") p = Proto::XRF; else if (w == "DCS" || w == "XLX") p = Proto::DCS; else if (w == "REF" || w == "DPLUS") p = Proto::REF;
    else { snprintf(msg, sizeof msg, "protocol must be XRF, DCS or REF"); return false; }
  }
  char mod = refMod;
  const int sp = s.indexOf(' ');
  if (sp > 0) { String m = s.substring(sp + 1); m.trim(); if (m.length() == 1 && isalpha((unsigned char)m[0])) mod = toupper((unsigned char)m[0]); else if (m.length()) { snprintf(msg, sizeof msg, "module must be a letter A-Z"); return false; } s = s.substring(0, sp); }
  long pt = 0; const int c = s.indexOf(':');
  if (c > 0) { pt = s.substring(c + 1).toInt(); s = s.substring(0, c); if (pt < 1 || pt > 65535) { snprintf(msg, sizeof msg, "port must be 1 to 65535"); return false; } }
  IPAddress ip;
  if (!ip.fromString(s.c_str()) || ip == IPAddress(0, 0, 0, 0)) { snprintf(msg, sizeof msg, "not an IP address: %.30s", s.c_str()); return false; }
  custom = true; customPort = pt == portOf(p) ? 0 : (uint16_t)pt;
  strlcpy(refName, p == Proto::REF ? "REF-IP" : p == Proto::DCS ? "DCS-IP" : "XRF-IP", sizeof refName);
  refMod = mod; refIp = ip; proto = p;
  prefProto = p == Proto::DCS ? 1 : p == Proto::REF ? 2 : 0; prefs.putUChar("proto", prefProto);
  snprintf(tgt, sizeof tgt, "%s %c", refName, refMod);
  prefs.putString("name", refName); prefs.putString("mod", String(refMod));
  prefs.putString("cust", ip.toString() + ":" + String((unsigned)curPort()));
  if (!isWanted) snprintf(msg, sizeof msg, "selected %s:%u module %c (%s) - press LINK", ip.toString().c_str(), (unsigned)curPort(), refMod, protoText(p));
  return true;
}

bool selectText(const char* text) {
  if (text && strchr(text, '.')) return selectAddress(text);
  char t[16]; int n = 0;
  for (const char* p = text; *p && n < 15; p++) if (isalnum((unsigned char)*p)) t[n++] = toupper((unsigned char)*p);
  t[n] = 0;
  char full[20];
  if (!strncmp(t, "XRF", 3) || !strncmp(t, "DCS", 3) || !strncmp(t, "REF", 3) || !strncmp(t, "XLX", 3)) strlcpy(full, t, sizeof full);
  else snprintf(full, sizeof full, "%s%s", protoPrefix(), t);
  int L = strlen(full);
  if (L < 6) { snprintf(msg, sizeof msg, "type the reflector number, e.g. 757"); return false; }
  char mod = L >= 7 ? full[6] : refMod;                                      // optional module letter right after the 3 characters
  full[6] = 0;
  return select(full, mod);
}

void setModule(char m) {
  if (m >= 'a' && m <= 'z') m -= 32;
  if (m < 'A' || m > 'Z') { snprintf(msg, sizeof msg, "module must be a letter A-Z"); return; }
  if (!refName[0]) { refMod = m; prefs.putString("mod", String(refMod)); snprintf(msg, sizeof msg, "module %c will be used for the next reflector", refMod); return; }   // no reflector yet: remember the letter for the next one
  select(refName, m);
}

void cycleModule() {
  char m = refMod + 1; if (m > 'Z') m = 'A';
  if (!refName[0]) { setModule(m); return; }
  select(refName, m);
}

void cycleProto() {
  prefProto = (prefProto + 1) % 3; prefs.putUChar("proto", prefProto);
  if (custom) {                                                              // a typed address: same address, the other protocol and its usual port
    strlcpy(refName, protoPrefix(), 4); strlcat(refName, "-IP", sizeof refName); proto = protoOf(refName); customPort = 0;
    prefs.putString("name", refName); prefs.putString("cust", refIp.toString() + ":" + String((unsigned)curPort()));
    snprintf(tgt, sizeof tgt, "%s %c", refName, refMod);
    if (!isWanted) snprintf(msg, sizeof msg, "selected %s:%u (%s) - press LINK", refIp.toString().c_str(), (unsigned)curPort(), protoText(proto));
    return;
  }
  if (strlen(refName) == 6) {                                                // same number on the other protocol, if that host exists
    char nn[8]; snprintf(nn, sizeof nn, "%s%s", protoPrefix(), refName + 3);
    IPAddress ip;
    if (lookupHost(nn, ip)) { select(nn, refMod); return; }
    snprintf(msg, sizeof msg, "%s is not in the list; type a number", nn);
  } else snprintf(msg, sizeof msg, "protocol for new numbers: %s", protoPrefix());
}

void begin() {
  prefs.begin("dextra", false);
  prefProto = prefs.getUChar("proto", 0); if (prefProto > 2) prefProto = 0;
  String n = prefs.getString("name", ""); String m = prefs.getString("mod", "D");
  if (m.length() && m[0] >= 'A' && m[0] <= 'Z') refMod = m[0];               // the module chosen even before any reflector was picked
  if (n.length() >= 6 && n.length() <= 7) {
    strlcpy(refName, n.c_str(), sizeof refName); refMod = m.length() ? m[0] : 'D'; proto = protoOf(refName);
    snprintf(tgt, sizeof tgt, "%s %c", refName, refMod); snprintf(msg, sizeof msg, "not linked (%s)", tgt);
    String cu = prefs.getString("cust", ""); const int cc = cu.indexOf(':');
    if (cc > 0 && refIp.fromString(cu.substring(0, cc).c_str())) { custom = true; const long pt = cu.substring(cc + 1).toInt(); customPort = pt > 0 && pt <= 65535 && pt != portOf(proto) ? (uint16_t)pt : 0; }
    else lookupHost(refName, refIp);
  }
  if (refName[0] && prefs.getBool("auto", false)) { isWanted = true; st = St::WAIT_WIFI; snprintf(msg, sizeof msg, "re-linking to %s", tgt); }   // stay linked across reboots
  String r = prefs.getString("recent", "");
  nRecents = 0;
  int start = 0;
  while (start < (int)r.length() && nRecents < 8) {
    int comma = r.indexOf(',', start); if (comma < 0) comma = r.length();
    String e = r.substring(start, comma);
    if (e.length() >= 8) { strlcpy(recents[nRecents++], e.c_str(), sizeof recents[0]); }
    start = comma + 1;
  }
}

bool link(const char* nm, char module) {
  if (isWanted) unlink();
  if (!select(nm, module)) return false;
  if (!custom) addRecent();                                  // a typed address is remembered as the selected target, not in the recent list
  prefs.putBool("auto", true);
  isWanted = true; st = St::WAIT_WIFI; retryAt = 0; tries = 0;
  snprintf(msg, sizeof msg, "linking to %s", tgt);
  Serial.printf("[dextra] link requested: %s via %s (%s)\n", tgt, protoText(proto), refIp.toString().c_str());
  return true;
}

void unlink() {
  endNetTx("unlinked");
  if (udpOpen && (st == St::LINKED || st == St::LINKING)) sendUnlink();
  closeSocket(); isWanted = false; st = St::OFF; prefs.putBool("auto", false);
  snprintf(msg, sizeof msg, "not linked%s%s", tgt[0] ? " " : "", tgt[0] ? tgt : "");
  Serial.println("[dextra] unlinked");
}

// DPlus: register our public IP with the DPlus authentication server (once per link; the server keeps it for hours). The reply is a list of
// gateways/reflectors that we do not need, so it is only drained.
static void authTask(void*) {
  WiFiClient c; bool ok = false;
  if (c.connect("auth.dstargateway.org", 20001, 5000)) {
    uint8_t b[56]; memset(b, ' ', sizeof b);
    b[0] = 0x38; b[1] = 0xC0; b[2] = 0x01; b[3] = 0x00;
    int n = strlen(devname::ownCall()); if (n > 7) n = 7; memcpy(b + 4, devname::ownCall(), n);
    memcpy(b + 12, "DV019999", 8); memcpy(b + 28, "W7IB2", 5); memcpy(b + 40, "DHS0257", 7);
    c.write(b, sizeof b);
    uint32_t t = millis();
    while (c.connected() && millis() - t < 5000) { while (c.available()) c.read(); delay(20); }
    c.stop(); ok = true;
  }
  authState = ok ? 2 : 3;
  vTaskDelete(nullptr);
}

static void startSession() {
  if (!refIp) lookupHost(refName, refIp);
  proto = protoOf(refName);
  closeSocket(); udp.begin(portOf(proto)); udpOpen = true;
  tries = 0; st = St::LINKING; stepAt = millis(); lastRx = millis();
  snprintf(msg, sizeof msg, "linking to %s", tgt);
  if (proto == Proto::REF) {
    step = 0; authState = 1;
    xTaskCreate(authTask, "dplusauth", 6144, nullptr, 1, nullptr);
    snprintf(msg, sizeof msg, "registering with the DPlus server");
    Serial.println("[dextra] DPlus: registering with auth.dstargateway.org");
  } else {
    sendLink();
    Serial.printf("[dextra] %s LINK sent to %s:%u as %s module %c -> %c\n", protoText(proto), refIp.toString().c_str(), curPort(), devname::ownCall(), DSTAR_MODULE, refMod);
  }
}

static void fail(const char* why) {
  Serial.printf("[dextra] %s\n", why);
  snprintf(msg, sizeof msg, "%s", why);
  endNetTx("link lost"); closeSocket(); st = St::FAILED; retryAt = millis() + RETRY_MS;
}

static void linkedUp(uint32_t now);

// Can we put a reflector call on the air right now? Returns "" or the reason it must be dropped.
static const char* txBlock() {
  const mmdvm::RfConfig& c = mmdvm::config();
  if (!c.dstar || c.dmr) return "modem not in D-STAR mode";
  if (echo::busy()) return "echo busy";
  if (mmdvm::info().cfg != mmdvm::CfgState::DONE) return "modem not configured";
  if ((mmdvm::statusFlags() & 1) || millis() - mmdvm::info().activityMs < 400) return "modem busy (RF activity)";
  return "";
}

static void onNetHeader(const uint8_t* h41, uint16_t stream, uint32_t now) {
  if (tx != Tx::IDLE || calib::active()) return;                  // reflectors repeat the header; one call at a time. Nothing while calibrating
  if (stream == doneStream && now - doneMs < 4000) return;        // late frames of a call that is already over
  if (rfStream && stream == rfStream) return;                     // our own stream echoed back
  memset(&call, 0, sizeof call);
  memcpy(call.my, h41 + 27, 8); for (int i = 7; i >= 0 && call.my[i] == ' '; i--) call.my[i] = 0;
  memcpy(call.sfx, h41 + 35, 4); for (int i = 3; i >= 0 && call.sfx[i] == ' '; i--) call.sfx[i] = 0;
  call.startMs = call.lastMs = now;
  netStream = stream; rCount = 0; rHead = 0; netEnded = false; lastNetMs = now; hdrMs = now;
  memcpy(netHdr, h41, 41);
  uint8_t gw[8], rep[8]; ownCall((char*)gw); memcpy(rep, gw, 8); gw[7] = 'G'; rep[7] = DSTAR_MODULE;
  netHdr[0] = netHdr[1] = netHdr[2] = 0;
  memcpy(netHdr + 3, gw, 8);                                      // RPT2 = our gateway
  memcpy(netHdr + 11, rep, 8);                                    // RPT1 = our module
  setCrc(netHdr);
  tx = Tx::BUFFERING;
  mmdvm::pushHeardNet(mmdvm::MODE_DSTAR, call.my, call.sfx, "CQCQCQ", tgt, "REF");
  Serial.printf("[dextra] reflector call from %s/%s\n", call.my, call.sfx);
}

static void onNetData(const uint8_t* d12, uint16_t stream, uint8_t seqByte, uint32_t now) {
  if (tx == Tx::IDLE || stream != netStream) return;
  lastNetMs = now; call.lastMs = now; call.frames++; mmdvm::updateHeardNet(call.frames);
  if (seqByte & 0x40) { netEnded = true; return; }                // last frame carries only the end pattern
  if (rCount < RING) { memcpy(ring[(rHead + rCount) % RING], d12, 12); rCount++; }
}

static void handlePacket(const uint8_t* p, int n, uint32_t now) {
  lastRx = now;
  // ── link control ──
  if (proto != Proto::REF) {
    if (n == 14 && memcmp(p + 10, "ACK", 3) == 0) {
      if (st == St::LINKING) linkedUp(now);
      return;
    }
    if (n == 14 && memcmp(p + 10, "NAK", 3) == 0) { fail("link refused by the reflector"); return; }
    if ((n == 11 || n == 19) && p[9] == ' ' && st == St::LINKED) { fail("reflector closed the link"); return; }
  } else {
    if (n == 5 && p[0] == 0x05 && p[1] == 0x00 && p[2] == 0x18 && p[3] == 0x00) {
      if (p[4] == 0x01 && st == St::LINKING && step == 1) { step = 2; tries = 0; stepAt = now; sendLink(); snprintf(msg, sizeof msg, "logging in"); }
      else if (p[4] == 0x00 && st == St::LINKED) fail("reflector closed the link");
      return;
    }
    if (n == 8 && p[0] == 0x08 && p[1] == 0xC0 && p[2] == 0x04 && p[3] == 0x00) {
      if (memcmp(p + 4, "OKRW", 4) == 0) { if (st == St::LINKING && step == 2) linkedUp(now); }
      else if (memcmp(p + 4, "BUSY", 4) == 0) fail("DPlus login refused (BUSY, or callsign not registered)");
      return;
    }
  }
  if (st != St::LINKED) return;
  // ── voice ──
  if (proto == Proto::XRF && n == 56 && memcmp(p, "DSVT", 4) == 0 && p[4] == 0x10) onNetHeader(p + 15, (uint16_t)((p[12] << 8) | p[13]), now);
  else if (proto == Proto::XRF && n == 27 && memcmp(p, "DSVT", 4) == 0 && p[4] == 0x20) onNetData(p + 15, (uint16_t)((p[12] << 8) | p[13]), p[14], now);
  else if (proto == Proto::REF && n == 58 && p[0] == 0x3A && p[1] == 0x80 && memcmp(p + 2, "DSVT", 4) == 0 && p[6] == 0x10) onNetHeader(p + 17, (uint16_t)((p[14] << 8) | p[15]), now);
  else if (proto == Proto::REF && n == 29 && p[0] == 0x1D && p[1] == 0x80 && memcmp(p + 2, "DSVT", 4) == 0 && p[6] == 0x20) onNetData(p + 17, (uint16_t)((p[14] << 8) | p[15]), p[16], now);
  else if (proto == Proto::REF && n == 32 && p[0] == 0x20 && p[1] == 0x80 && memcmp(p + 2, "DSVT", 4) == 0 && p[6] == 0x20) {
    static const uint8_t none[12] = {0};
    onNetData(none, (uint16_t)((p[14] << 8) | p[15]), p[16] | 0x40, now);
  }
  else if (proto == Proto::DCS && n >= 100 && memcmp(p, "0001", 4) == 0) {
    const uint16_t sid = (uint16_t)(p[43] | (p[44] << 8)); const uint8_t seq = p[45];
    if (tx == Tx::IDLE && !(seq & 0x40)) { uint8_t h[41]; memcpy(h, p + 4, 39); h[39] = h[40] = 0; onNetHeader(h, sid, now); }   // every DCS frame carries the header
    onNetData(p + 46, sid, seq, now);
  }
}

static void sendVoiceHeader(const uint8_t* h41, uint16_t stream);
static void sendVoice(const uint8_t* d12, uint16_t stream, uint8_t seq);
static void sendLastFrame(uint16_t stream, uint8_t seq);

// DPlus does not tell the reflector our module until we transmit: send a short silent transmission (as xlxd does) once the link is up.
static void dplusAnnounce() {
  uint8_t h[41]; memset(h, 0, 41);
  uint8_t cs[8]; ownCall((char*)cs);
  char rc[8]; memset(rc, ' ', 8); memcpy(rc, refName, strlen(refName)); rc[7] = refMod;
  memcpy(h + 3, rc, 8);
  cs[7] = DSTAR_MODULE; memcpy(h + 11, cs, 8);
  memcpy(h + 19, "CQCQCQ  ", 8); memcpy(h + 27, cs, 8); memcpy(h + 35, "    ", 4);
  setCrc(h);
  uint16_t sid = (uint16_t)(esp_random() & 0xFFFF); if (!sid) sid = 1;
  static const uint8_t silence[12] = { 0x9E, 0x8D, 0x32, 0x88, 0x26, 0x1A, 0x3F, 0x61, 0xE8, 0x55, 0x2D, 0x16 };
  sendVoiceHeader(h, sid);
  for (uint8_t i = 0; i < 3; i++) sendVoice(silence, sid, i);
  sendLastFrame(sid, 3);
  Serial.println("[dextra] DPlus: module announcement sent");
}

static void linkedUp(uint32_t now) {
  st = St::LINKED; nextPoll = now + POLL_MS; lastRx = now;
  snprintf(msg, sizeof msg, "linked to %s", tgt);
  Serial.printf("[dextra] LINKED to %s (%s)\n", tgt, protoText(proto));
  if (proto == Proto::REF) dplusAnnounce();
}

static void serviceTx(uint32_t now) {
  const mmdvm::Info& m = mmdvm::info();
  switch (tx) {
    case Tx::IDLE: break;
    case Tx::BUFFERING:
      if (rCount >= 6 || (int32_t)(now - hdrMs) >= (int32_t)PREBUFFER_MS) {
        const char* why = txBlock();
        if (why[0]) { snprintf(txNote, sizeof txNote, "%s", why); txNoteMs = millis(); Serial.printf("[dextra] reflector call NOT transmitted: %s\n", why); call.txed = false; toIdle(); break; }
        txNote[0] = 0; call.txed = true;
        nak0 = m.naks;
        mmdvm::sendDStarHeader(netHdr);
        int rep = mmdvm::dstarSpace(); space = rep > 4 ? rep - 4 : 0;
        lastSeq = mmdvm::statusSeq(); txStartMs = now; tx = Tx::TX;
        Serial.printf("[dextra] TX header sent to RF (%d frames buffered, modem space %d)\n", rCount, rep);
      }
      break;
    case Tx::TX:
      if (now - txStartMs > TX_CAP_MS) { endNetTx("3 min cap"); break; }
      if (m.naks != nak0 && (m.lastNakCmd == 0x10 || m.lastNakCmd == 0x11)) { endNetTx("modem NAK"); break; }
      if (mmdvm::statusSeq() != lastSeq) { lastSeq = mmdvm::statusSeq(); space = mmdvm::dstarSpace(); }
      while (space > 4 && rCount > 0) { mmdvm::sendDStarData(ring[rHead]); rHead = (rHead + 1) % RING; rCount--; space--; }
      if (rCount == 0 && (netEnded || (int32_t)(now - lastNetMs) > (int32_t)STREAM_GAP_MS)) {
        mmdvm::sendDStarEot(); tx = Tx::TAIL; tailMs = now;
        Serial.printf("[dextra] reflector call finished (%lu frames), EOT sent\n", (unsigned long)call.frames);
      }
      break;
    case Tx::TAIL:
      if ((now - tailMs > 800 && !(mmdvm::statusFlags() & 1)) || now - tailMs > 6000) toIdle();
      break;
  }
}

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
    uint8_t buf[600]; int len = udp.read(buf, sizeof buf);
    if (len > 0) handlePacket(buf, len, now);
    if (!isWanted || st == St::FAILED) return;
  }
  if (st == St::LINKING) {
    if (proto == Proto::REF && step == 0) {                                     // waiting for the DPlus registration
      if (authState == 2 || authState == 3) {
        Serial.printf("[dextra] DPlus registration %s\n", authState == 2 ? "done" : "FAILED (linking anyway)");
        step = 1; tries = 0; stepAt = now; sendLink(); snprintf(msg, sizeof msg, "connecting to %s", tgt);
      } else if (now - stepAt > 15000) { step = 1; tries = 0; stepAt = now; sendLink(); }
      return;
    }
    if (now - stepAt > LINK_TIMEOUT_MS) { if (++tries >= 4) { fail("no answer from the reflector"); return; } stepAt = now; sendLink(); }
  } else if (st == St::LINKED) {
    if ((int32_t)(now - nextPoll) >= 0) { sendPoll(); nextPoll = now + POLL_MS; }
    if (now - lastRx > DEAD_MS) { fail("lost the reflector (no polls)"); return; }
    serviceTx(now);
  }
}

// ── RF -> reflector ──
static void sendVoiceHeader(const uint8_t* h41, uint16_t stream) {
  if (proto == Proto::XRF) {
    uint8_t p[56] = { 'D','S','V','T', 0x10, 0,0,0, 0x20, 0x00, 0x01, 0x02, (uint8_t)(stream >> 8), (uint8_t)stream, 0x80 };
    memcpy(p + 15, h41, 41); sendRaw(p, 56);
  } else if (proto == Proto::REF) {
    uint8_t p[58] = { 0x3A, 0x80, 'D','S','V','T', 0x10, 0,0,0, 0x20, 0x00, 0x01, 0x02, (uint8_t)(stream >> 8), (uint8_t)stream, 0x80 };
    memcpy(p + 17, h41, 41); sendRaw(p, 58);
  }                                                                              // DCS repeats the header inside every voice frame
}
static void sendDcsFrame(const uint8_t* d12, uint16_t stream, uint8_t seq, bool last) {
  uint8_t p[100]; memset(p, 0, sizeof p);
  memcpy(p, "0001", 4); memcpy(p + 4, rfHdr, 39);
  p[43] = stream & 0xFF; p[44] = stream >> 8; p[45] = seq | (last ? 0x40 : 0);
  if (last) { static const uint8_t e[12] = { 0x55,0xC8,0x7A,0,0,0,0,0,0, 0x25,0x1A,0xC6 }; memcpy(p + 46, e, 12); }
  else memcpy(p + 46, d12, 12);
  p[58] = rfCount & 0xFF; p[59] = (rfCount >> 8) & 0xFF; p[60] = (rfCount >> 16) & 0xFF; rfCount++;
  p[61] = 0x01; p[63] = 0x21;
  sendRaw(p, 100);
}
static void sendVoice(const uint8_t* d12, uint16_t stream, uint8_t seq) {
  if (proto == Proto::XRF) {
    uint8_t p[27] = { 'D','S','V','T', 0x20, 0,0,0, 0x20, 0x00, 0x01, 0x02, (uint8_t)(stream >> 8), (uint8_t)stream, seq };
    memcpy(p + 15, d12, 12); sendRaw(p, 27);
  } else if (proto == Proto::REF) {
    uint8_t p[29] = { 0x1D, 0x80, 'D','S','V','T', 0x20, 0,0,0, 0x20, 0x00, 0x01, 0x02, (uint8_t)(stream >> 8), (uint8_t)stream, seq };
    memcpy(p + 17, d12, 12); sendRaw(p, 29);
  } else sendDcsFrame(d12, stream, seq, false);
}
static void sendLastFrame(uint16_t stream, uint8_t seq) {
  if (proto == Proto::XRF) {
    uint8_t p[27] = { 'D','S','V','T', 0x20, 0,0,0, 0x20, 0x00, 0x01, 0x02, (uint8_t)(stream >> 8), (uint8_t)stream, (uint8_t)(seq | 0x40),
                      0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,0xC8,0x7A, 0x00 };
    sendRaw(p, 27);
  } else if (proto == Proto::REF) {
    uint8_t p[32] = { 0x20, 0x80, 'D','S','V','T', 0x20, 0,0x81,0, 0x20, 0x00, 0x01, 0x02, (uint8_t)(stream >> 8), (uint8_t)stream, (uint8_t)(seq | 0x40),
                      0x55,0xC8,0x7A, 0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55, 0x25,0x1A,0xC6 };
    sendRaw(p, 32);
  } else sendDcsFrame(nullptr, stream, seq, true);
}

void onRfHeader(const uint8_t* h) {
  rfActive = false; rfCmd = false;
  if (st != St::LINKED) return;
  // RF commands in UR: 7 spaces + 'U' = unlink; 7 spaces + 'E' = echo (handled by the echo module, not sent to the reflector)
  if (memcmp(h + 19, "       U", 8) == 0) { rfCmd = true; Serial.println("[dextra] RF command: unlink"); unlink(); return; }
  if (memcmp(h + 19, "       E", 8) == 0) { rfCmd = true; return; }
  if (!mmdvm::config().dstar || mmdvm::config().dmr) return;
  memcpy(rfHdr, h, 41);
  uint8_t cs[8]; ownCall((char*)cs);
  char refcall[8]; memset(refcall, ' ', 8); memcpy(refcall, refName, strlen(refName)); refcall[7] = refMod;
  memcpy(rfHdr + 3, refcall, 8);                                  // RPT2 = the reflector module
  cs[7] = DSTAR_MODULE; memcpy(rfHdr + 11, cs, 8);                // RPT1 = our module
  memcpy(rfHdr + 19, "CQCQCQ  ", 8);
  setCrc(rfHdr);
  rfStream = (uint16_t)(esp_random() & 0xFFFF); if (!rfStream) rfStream = 1;
  rfSeq = 0; rfActive = true;
  sendVoiceHeader(rfHdr, rfStream);
}

void onRfData(const uint8_t* d12) {
  if (!rfActive || st != St::LINKED) return;
  if (d12[9] == 0x55 && d12[10] == 0x2D && d12[11] == 0x16) rfSeq = 0;            // the sync frame always starts a 21-frame superframe
  sendVoice(d12, rfStream, rfSeq);
  rfSeq = (rfSeq + 1) % 21;
}

void onRfEnd() {
  if (rfCmd) { rfCmd = false; return; }
  if (!rfActive) return;
  rfActive = false;
  if (st != St::LINKED) return;
  sendLastFrame(rfStream, rfSeq);
}

static bool containsNoCase(const char* hay, const char* needle) {
  if (!*needle) return true;
  for (const char* h = hay; *h; h++) { const char* a = h; const char* b = needle; while (*a && *b && toupper((unsigned char)*a) == toupper((unsigned char)*b)) { a++; b++; } if (!*b) return true; }
  return false;
}
String searchJson(const char* type, const char* q, int maxn) {
  int cnt = 0;
  const DextraHost* t = hostdb::dextra(!strcmp(type, "dcs") ? hostdb::DCS : !strcmp(type, "ref") ? hostdb::REF : hostdb::XRF, cnt);
  String out = "["; int n = 0;
  for (int i = 0; i < cnt && n < maxn; i++) {
    if (!containsNoCase(t[i].name, q)) continue;
    if (n++) out += ",";
    out += "{\"n\":\""; out += t[i].name; out += "\",\"ip\":\""; out += t[i].ip; out += "\"}";
  }
  return out + "]";
}

}  // namespace dextra
