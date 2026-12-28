#include "dmr_net.h"
#include "../devname.h"
#include <WiFi.h>
#include <WiFiUdp.h>
#include <mbedtls/sha256.h>
#include "config.h"
#include "../modem/mmdvm.h"
#include "dmr_db.h"
#include "dmr_voice.h"
#include <Preferences.h>
#include "../net/wifi_mgr.h"
#if __has_include("dmr_secrets.h")
#include "dmr_secrets.h"                 // DMRNET_* (git-ignored)
#define HAVE_DMR_SECRETS 1
#endif
#include "logtee.h"            // LAST include: from here on Serial is the logging tee (browser log viewer)

namespace dmrnet {

static const uint32_t PING_MS = 5000, STEP_TIMEOUT_MS = 2500;
static const int MAX_MISSED_PONGS = 5;

static char    tHost[64] = "", tPass[65] = "", tOpts[160] = "", tName[40] = "";
static uint16_t tPort = 62031;
static uint32_t tId = 0;
static bool     isEnabled = false;
static St       st = St::OFF;
static WiFiUDP  udp;
static bool     udpOpen = false;
static IPAddress masterIp;
static uint8_t  salt[4];
static uint32_t stepAt = 0, nextPing = 0, retryAt = 0, rx = 0, nPings = 0;
static int      tries = 0, missed = 0;
static char     msg[80] = "disabled";
static NetCall  call;

static const char* NAMES[] = { "off", "waiting for Wi-Fi", "logging in", "authenticating", "configuring", "options", "connected", "failed" };
St state() { return st; }
const char* stateName() { return NAMES[(int)st]; }
const char* message() { return msg; }
const char* targetName() { return tName[0] ? tName : tHost; }
bool connected() { return st == St::UP; }
bool enabled() { return isEnabled; }
uint32_t rxPackets() { return rx; }
uint32_t pings() { return nPings; }
uint32_t id() { return tId; }
const NetCall& lastCall() { return call; }
IPAddress hostIp() { return st == St::UP ? masterIp : IPAddress(0, 0, 0, 0); }

void setTarget(const char* host, uint16_t port, uint32_t id, const char* password, const char* options, const char* name) {
  strlcpy(tHost, host, sizeof tHost); tPort = port; tId = id;
  strlcpy(tPass, password, sizeof tPass); strlcpy(tOpts, options ? options : "", sizeof tOpts); strlcpy(tName, name ? name : "", sizeof tName);
}

// ── talkgroup ("room") selection: the static talkgroup asked of the master in RPTO. 0 = the default list from dmr_secrets.h ──
static Preferences tgPrefs;
static uint32_t selTg = 0, recents[RECENT_MAX];
static int nRecent = 0;
static char defOpts[160] = "";

static void applyOptions() {
  if (selTg) snprintf(tOpts, sizeof tOpts, "TS2_1=%lu", (unsigned long)selTg); else strlcpy(tOpts, defOpts, sizeof tOpts);
}
static bool univ = false;
bool universal() { return univ; }
void setUniversal(bool on) { univ = on; tgPrefs.putBool("univ", on); Serial.printf("[dmrnet] universal channel: %s\n", on ? "on" : "off"); }
uint32_t txDst(uint32_t dst, bool group) { return (univ && group && selTg) ? selTg : dst; }
uint32_t talkgroup() { return selTg; }
int recentCount() { return nRecent; }
uint32_t recentTg(int i) { return (i >= 0 && i < nRecent) ? recents[i] : 0; }
const char* options() { return tOpts; }

bool setTalkgroup(uint32_t tg) {
  if (tg > 16777215UL) return false;
  selTg = tg; tgPrefs.putUInt("tg", tg);
  if (tg) {                                                       // newest first, no duplicates
    int at = 0; while (at < nRecent && recents[at] != tg) at++;
    if (at == nRecent && nRecent < RECENT_MAX) nRecent++;
    if (at >= RECENT_MAX) at = RECENT_MAX - 1;
    memmove(recents + 1, recents, at * sizeof recents[0]); recents[0] = tg;
    tgPrefs.putBytes("rec", recents, nRecent * sizeof recents[0]);
  }
  applyOptions();
  Serial.printf("[dmrnet] talkgroup: %s\n", tg ? tOpts : "default list");
  if (isEnabled) { enable(false); enable(true); }                 // log in again so the master gets the new options
  else snprintf(msg, sizeof msg, "off (%s)", targetName());
  return true;
}

// ── network login: saved from the web page (flash, namespace "dmrcfg"), else dmr_secrets.h if it was built in, else none ──
static int cfgSrc = 0;                                            // 0 none, 1 web page, 2 dmr_secrets.h
static bool passSet = false;
const char* host() { return tHost; }
uint16_t port() { return tPort; }
const char* defaultOptions() { return defOpts; }
bool hasPassword() { return passSet; }
int source() { return cfgSrc; }

static uint32_t loginId(uint32_t fallback) { return (devname::dmrId() ? devname::dmrId() : fallback) * 100 + (uint32_t)devname::essid(); }

static void loadTarget() {
  Preferences p; p.begin("dmrcfg", false);
  const String h = p.getString("host", "");
  if (h.length()) {
    setTarget(h.c_str(), p.getUShort("port", 62031), loginId(devname::ownId()), p.getString("pass", "").c_str(), p.getString("opts", "").c_str(), p.getString("name", "").c_str());
    cfgSrc = 1;
  }
  p.end();
#ifdef HAVE_DMR_SECRETS
  if (!cfgSrc) {
    setTarget(DMRNET_HOST, DMRNET_PORT, loginId((uint32_t)(DMRNET_ID / 100)), DMRNET_PASSWORD, DMRNET_OPTIONS, DMRNET_NAME);
    cfgSrc = 2;
  }
#endif
  passSet = tPass[0] != 0;
  strlcpy(defOpts, tOpts, sizeof defOpts);
}

bool saveNetwork(const char* host, uint16_t port, const char* password, const char* options, const char* name) {
  Preferences p; p.begin("dmrcfg", false);
  if (!host[0]) p.clear();                                        // empty server: forget the web settings
  else {
    p.putString("host", host); p.putUShort("port", port); p.putString("opts", options); p.putString("name", name);
    p.putString("pass", password);
  }
  p.end();
  return true;
}

String savedPassword() {
  if (cfgSrc == 0) return String();
  return String(tPass);
}

void begin() {
  tgPrefs.begin("dmr", false);
  selTg = tgPrefs.getUInt("tg", 0);
  univ = tgPrefs.getBool("univ", false);
  nRecent = tgPrefs.getBytes("rec", recents, sizeof recents) / sizeof recents[0];
  loadTarget();
#ifdef DMR_TEST_HOST                                              // bench build only: talk to tools/fake_master.py instead of a real network
  setTarget(DMR_TEST_HOST, 62031, tId, "testpass123", defOpts, "TEST master");
  cfgSrc = 2;
#endif
  if (!cfgSrc) { snprintf(msg, sizeof msg, "no network configured"); return; }
  applyOptions();
  snprintf(msg, sizeof msg, "off (%s)", targetName());
  if (tgPrefs.getBool("auto", false)) enable(true);               // stay on the network across reboots (dropped again if the mode is not DMR)
}

static void closeSocket() { if (udpOpen) { udp.stop(); udpOpen = false; } }

void enable(bool on) {
  if (on == isEnabled) return;
  if (on && !tHost[0]) { snprintf(msg, sizeof msg, "no network configured"); return; }
  isEnabled = on;
  tgPrefs.putBool("auto", on);
  if (!on) {
    if (st == St::UP && udpOpen) {                                // polite logout: RPTCL + repeater id
      uint8_t p[9]; memcpy(p, "RPTCL", 5); p[5] = tId >> 24; p[6] = tId >> 16; p[7] = tId >> 8; p[8] = tId;
      udp.beginPacket(masterIp, tPort); udp.write(p, 9); udp.endPacket();
    }
    closeSocket(); st = St::OFF; snprintf(msg, sizeof msg, "off (%s)", targetName());
    Serial.println("[dmrnet] disabled");
  } else {
    st = St::WAIT_WIFI; tries = 0; retryAt = 0;
    snprintf(msg, sizeof msg, "starting"); Serial.printf("[dmrnet] enabled: %s:%u as %lu\n", tHost, tPort, (unsigned long)tId);
  }
}

// ── packet builders ──
static void idBytes(uint8_t* p) { p[0] = tId >> 24; p[1] = tId >> 16; p[2] = tId >> 8; p[3] = tId; }
static void sendRaw(const uint8_t* p, int n) { udp.beginPacket(masterIp, tPort); udp.write(p, n); udp.endPacket(); }

static void sendLogin() { uint8_t p[8]; memcpy(p, "RPTL", 4); idBytes(p + 4); sendRaw(p, 8); }

static void sendAuth() {
  uint8_t p[40]; memcpy(p, "RPTK", 4); idBytes(p + 4);
  uint8_t in[4 + 65]; memcpy(in, salt, 4); int pl = strlen(tPass); memcpy(in + 4, tPass, pl);
  mbedtls_sha256_context ctx; mbedtls_sha256_init(&ctx); mbedtls_sha256_starts(&ctx, 0);
  mbedtls_sha256_update(&ctx, in, 4 + pl); mbedtls_sha256_finish(&ctx, p + 8); mbedtls_sha256_free(&ctx);
  sendRaw(p, 40);
}

static void put(char* buf, int off, int len, const char* s) {           // left-justified, space padded, truncated
  int n = strlen(s); if (n > len) n = len;
  memcpy(buf + off, s, n);
}
static void sendConfig() {                                              // 302 bytes, same layout as MMDVMHost's CDMRNetwork::writeConfig
  char b[302]; memset(b, ' ', sizeof b);
  memcpy(b, "RPTC", 4); idBytes((uint8_t*)b + 4);
  const mmdvm::RfConfig& c = mmdvm::config();
  char t[40];
  put(b, 8, 8, devname::ownCall());
  snprintf(t, sizeof t, "%09lu", (unsigned long)(c.rxHz + c.rxOffsetHz)); put(b, 16, 9, t);
  snprintf(t, sizeof t, "%09lu", (unsigned long)(c.txHz + c.txOffsetHz)); put(b, 25, 9, t);
  snprintf(t, sizeof t, "%02u", 1U); put(b, 34, 2, t);                                  // power in watts (hotspot: 1)
  snprintf(t, sizeof t, "%02u", c.dmrColorCode); put(b, 36, 2, t);
  snprintf(t, sizeof t, "%08f", devname::station().lat); put(b, 38, 8, t);
  snprintf(t, sizeof t, "%09f", devname::station().lon); put(b, 46, 9, t);
  put(b, 55, 3, "000");
  put(b, 58, 20, devname::station().place); put(b, 78, 19, devname::station().country);
  b[97] = '4';                                                                         // 4 = simplex hotspot
  { char u[64]; snprintf(u, sizeof u, "https://www.qrz.com/db/%s", devname::ownCall()); put(b, 98, 124, u); }
  snprintf(t, sizeof t, "SuperSpot4 v%s", FW_VERSION); put(b, 222, 40, t);
  put(b, 262, 40, "ESP32");
  sendRaw((const uint8_t*)b, sizeof b);
}
static void sendOptions() {
  uint8_t p[8 + 160]; memcpy(p, "RPTO", 4); idBytes(p + 4);
  int n = strlen(tOpts); memcpy(p + 8, tOpts, n); sendRaw(p, 8 + n);
}
static void sendPing() { uint8_t p[11]; memcpy(p, "RPTPING", 7); idBytes(p + 7); sendRaw(p, 11); nPings++; }

bool sendDmrd(uint8_t seq, uint32_t src, uint32_t dst, uint8_t flags, uint32_t streamId, const uint8_t* burst33) {
  if (st != St::UP || !udpOpen) return false;
  uint8_t p[55]; memcpy(p, "DMRD", 4); p[4] = seq;
  p[5] = src >> 16; p[6] = src >> 8; p[7] = src; p[8] = dst >> 16; p[9] = dst >> 8; p[10] = dst;
  idBytes(p + 11); p[15] = flags;
  p[16] = streamId >> 24; p[17] = streamId >> 16; p[18] = streamId >> 8; p[19] = streamId;
  memcpy(p + 20, burst33, 33); p[53] = 0; p[54] = 0;              // BER, RSSI: not reported
  sendRaw(p, 55);
  return true;
}

static void fail(const char* why) {
  Serial.printf("[dmrnet] %s\n", why);
  snprintf(msg, sizeof msg, "%s", why);
  closeSocket(); st = St::FAILED;
  retryAt = millis() + 30000;                                     // try again in 30 s
}

static void startSession() {
  if (!masterIp.fromString(tHost)) {                              // numeric address, else a DNS name
    if (!WiFi.hostByName(tHost, masterIp)) { snprintf(msg, sizeof msg, "cannot resolve %s", tHost); retryAt = millis() + 15000; st = St::WAIT_WIFI; return; }
  }
  closeSocket(); udp.begin(62033); udpOpen = true;
  tries = 0; missed = 0; st = St::LOGIN; sendLogin(); stepAt = millis();
  snprintf(msg, sizeof msg, "logging in to %s", targetName());
  Serial.printf("[dmrnet] login sent to %s:%u\n", masterIp.toString().c_str(), tPort);
}

static void handlePacket(const uint8_t* p, int n, uint32_t now) {
  rx++;
  if (n >= 6 && memcmp(p, "RPTACK", 6) == 0) {
    if (st == St::LOGIN && n >= 10) { memcpy(salt, p + 6, 4); st = St::AUTH; sendAuth(); stepAt = now; tries = 0; snprintf(msg, sizeof msg, "authenticating"); }
    else if (st == St::AUTH)   { st = St::CONFIG; sendConfig(); stepAt = now; tries = 0; snprintf(msg, sizeof msg, "sending configuration"); }
    else if (st == St::CONFIG) {
      if (tOpts[0]) { st = St::OPTIONS; sendOptions(); stepAt = now; tries = 0; snprintf(msg, sizeof msg, "sending options"); }
      else { st = St::UP; nextPing = now + PING_MS; snprintf(msg, sizeof msg, "connected: %s", targetName()); Serial.println("[dmrnet] CONNECTED"); }
    }
    else if (st == St::OPTIONS) { st = St::UP; nextPing = now + PING_MS; snprintf(msg, sizeof msg, "connected: %s", targetName()); Serial.println("[dmrnet] CONNECTED (options accepted)"); }
  } else if (n >= 6 && memcmp(p, "MSTNAK", 6) == 0) {
    fail(st == St::AUTH ? "login refused: wrong password or ID" : "refused by the master");
  } else if (n >= 7 && memcmp(p, "MSTPONG", 7) == 0) {
    missed = 0;
  } else if (n >= 5 && memcmp(p, "MSTCL", 5) == 0) {
    fail("master closed the connection");
  } else if (n >= 53 && memcmp(p, "DMRD", 4) == 0 && st == St::UP) {             // traffic from the network
    uint32_t src = (p[5] << 16) | (p[6] << 8) | p[7], dst = (p[8] << 16) | (p[9] << 8) | p[10];
    uint8_t flags = p[15];
    uint8_t slot = (flags & 0x80) ? 2 : 1; bool group = !(flags & 0x40);
    if (call.src != src || call.dst != dst || call.slot != slot || now - call.lastMs > 2000) { call.frames = 0;
      { char cs[12]; if (!dmrdb::lookup(src, cs, sizeof cs)) snprintf(cs, sizeof cs, "%lu", (unsigned long)src);
        char to[12]; snprintf(to, sizeof to, "%s %lu", group ? "TG" : "ID", (unsigned long)dst); char via[10]; snprintf(via, sizeof via, "TS%u %.14s", slot, tName);
        mmdvm::pushHeardNet(mmdvm::MODE_DMR, cs, "", to, via, "NET"); }
      Serial.printf("[dmrnet] NET RX %lu -> %s %lu TS%u" "\n", (unsigned long)src, group ? "TG" : "ID", (unsigned long)dst, slot); }
    dmrvoice::onNetPacket(p);
    call.src = src; call.dst = dst; call.slot = slot; call.group = group; call.frames++; call.lastMs = now; mmdvm::updateHeardNet(call.frames);
  }
}

void service(uint32_t now) {
  if (!isEnabled) return;
  if (!wifimgr::connected()) { if (st != St::WAIT_WIFI) { closeSocket(); st = St::WAIT_WIFI; snprintf(msg, sizeof msg, "waiting for Wi-Fi"); } return; }
  if (st == St::WAIT_WIFI || (st == St::FAILED && (int32_t)(now - retryAt) >= 0)) {
    if ((int32_t)(now - retryAt) >= 0) startSession();
    return;
  }
  if (st == St::FAILED || st == St::OFF) return;

  // receive everything waiting
  int n;
  while ((n = udp.parsePacket()) > 0) {
    uint8_t buf[400]; int len = udp.read(buf, sizeof buf);
    if (len > 0) handlePacket(buf, len, now);
    if (!isEnabled || st == St::FAILED) return;
  }

  switch (st) {
    case St::LOGIN: case St::AUTH: case St::CONFIG: case St::OPTIONS:
      if (now - stepAt > STEP_TIMEOUT_MS) {
        if (++tries >= 4) { fail("no answer from the master"); break; }
        stepAt = now;                                              // resend the current step
        if (st == St::LOGIN) sendLogin(); else if (st == St::AUTH) sendAuth(); else if (st == St::CONFIG) sendConfig(); else sendOptions();
      }
      break;
    case St::UP:
      if ((int32_t)(now - nextPing) >= 0) {
        if (++missed > MAX_MISSED_PONGS) { fail("lost the master (no pong)"); break; }
        sendPing(); nextPing = now + PING_MS;
      }
      break;
    default: break;
  }
}

}  // namespace dmrnet
