#include "wifi_mgr.h"
#include "../devname.h"
#include <WiFi.h>
#include <esp_wifi.h>
#include <Preferences.h>
#include <DNSServer.h>
#include "secrets.h"                         // WIFI_NETWORKS[] / N_NETS: first-boot seed only (git-ignored)
#include "logtee.h"            // LAST include: from here on Serial is the logging tee (browser log viewer)

namespace wifimgr {

static const int MAX_SAVED = 6;
static const int MAX_SCAN  = 12;
static const uint32_t CONNECT_TIMEOUT_MS = 15000;

struct Saved { char ssid[33]; char pass[65]; };
static Saved nets[MAX_SAVED];
static int   nNets = 0;
static Preferences prefs;

// Scan results shown to the UI (main task only) and a staging copy written by the scan task.
static ScanItem scanList[MAX_SCAN];
static int      nScan = 0;
static ScanItem stage[MAX_SCAN];
static int      nStage = 0;
static volatile bool scanReq = false, scanRunning = false, scanFresh = false;
static uint32_t scanStartMs = 0;

enum class St : uint8_t { SCAN, CONNECT, CONNECTED, WAIT };
static St       st = St::WAIT;
static uint32_t retryAt = 0, connectStart = 0;
static char     msg[80] = "starting";

// auto-connect candidates (saved networks currently visible), strongest first
static int  cand[MAX_SAVED];
static int  nCand = 0, candIdx = 0;
static bool autoMode = true;                 // false while a manual connectTo() attempt is running
static Saved pending;                        // network being connected to now
static bool  pendingSave = false;
static bool  fastTry = false;                // quick rejoin of the last network after a dropout (skips the scan; short timeout)
static const uint32_t FAST_TIMEOUT_MS = 6000;

// ── persistence ──
static void save() {
  prefs.putUChar("n", nNets);
  for (int i = 0; i < nNets; i++) {
    char k[8];
    snprintf(k, sizeof k, "s%d", i); prefs.putString(k, nets[i].ssid);
    snprintf(k, sizeof k, "p%d", i); prefs.putString(k, nets[i].pass);
  }
}
static void load() {
  nNets = prefs.getUChar("n", 0);
  if (nNets > MAX_SAVED) nNets = 0;
  for (int i = 0; i < nNets; i++) {
    char k[8];
    snprintf(k, sizeof k, "s%d", i); prefs.getString(k, nets[i].ssid, sizeof nets[i].ssid);
    snprintf(k, sizeof k, "p%d", i); prefs.getString(k, nets[i].pass, sizeof nets[i].pass);
  }
  if (nNets == 0) {                          // first boot: seed from secrets.h
    for (int i = 0; i < N_NETS && nNets < MAX_SAVED; i++) {
      strlcpy(nets[nNets].ssid, WIFI_NETWORKS[i].ssid, sizeof nets[nNets].ssid);
      strlcpy(nets[nNets].pass, WIFI_NETWORKS[i].pass, sizeof nets[nNets].pass);
      nNets++;
    }
    save();
    Serial.printf("[wifi] first boot: seeded %d network(s) from secrets.h\n", nNets);
  }
}
static int findSaved(const char* ssid) {
  for (int i = 0; i < nNets; i++) if (strcmp(nets[i].ssid, ssid) == 0) return i;
  return -1;
}
static void promote(const char* ssid, const char* pass) {     // add or update, and move to the front (most recently used)
  int i = findSaved(ssid);
  Saved s; strlcpy(s.ssid, ssid, sizeof s.ssid); strlcpy(s.pass, pass, sizeof s.pass);
  if (i < 0) { if (nNets < MAX_SAVED) nNets++; i = nNets - 1; }
  for (int j = i; j > 0; j--) nets[j] = nets[j - 1];
  nets[0] = s;
  save();
}

int  savedCount() { return nNets; }
const char* savedSsid(int i) { return (i >= 0 && i < nNets) ? nets[i].ssid : ""; }
bool isSaved(const char* ssid) { return findSaved(ssid) >= 0; }
bool forget(const char* ssid) {
  int i = findSaved(ssid);
  if (i < 0) return false;
  bool wasCurrent = WiFi.status() == WL_CONNECTED && WiFi.SSID() == ssid;
  for (int j = i; j < nNets - 1; j++) nets[j] = nets[j + 1];
  nNets--;
  save();
  snprintf(msg, sizeof msg, "forgot %s", ssid);
  Serial.printf("[wifi] forgot '%s'\n", ssid);
  if (wasCurrent) { WiFi.disconnect(); st = St::WAIT; retryAt = millis() + 500; autoMode = true; }
  return true;
}

// ── status ──
bool connected() { return WiFi.status() == WL_CONNECTED; }
int  rssi() { return connected() ? WiFi.RSSI() : 0; }
String ssid() { return connected() ? WiFi.SSID() : String(""); }
IPAddress ip() { return WiFi.localIP(); }
const char* lastMessage() { return msg; }
int retryInSec() { if (st != St::WAIT || connected()) return -1; const int32_t d = (int32_t)(retryAt - millis()); return d > 0 ? (d + 999) / 1000 : 0; }
const char* stateName() {
  switch (st) { case St::SCAN: return "scanning"; case St::CONNECT: return "connecting"; case St::CONNECTED: return "connected"; default: return "searching"; }
}

// ── scanning ──
// The Arduino async scan was unreliable while connected (reported "failed" or an instant empty result), while the blocking
// scan works. So scans run as blocking calls on their own task and hand the result over through a staging copy.
// 120 ms per channel keeps a full scan to ~1.5-2 s (300 ms took 4-7 s). The radio hops channels during a scan, so reflector
// traffic can drop for that time: scans happen when the user asks or when no link is up.
static void scanTaskFn(void*) {
  for (;;) {
    if (scanReq) {
      scanRunning = true; scanReq = false;                    // this order: scanning() must never read false in between
      int n = WiFi.scanNetworks(false, false, false, 120);
      if (n < 0) { vTaskDelay(pdMS_TO_TICKS(300)); n = WiFi.scanNetworks(false, false, false, 120); }   // one retry
      int cnt = 0;
      ScanItem tmp[MAX_SCAN];
      for (int i = 0; i < n; i++) {
        String s = WiFi.SSID(i);
        if (s.length() == 0 || s.length() > 32) continue;       // hidden or invalid
        int dup = -1;
        for (int j = 0; j < cnt; j++) if (strcmp(tmp[j].ssid, s.c_str()) == 0) dup = j;
        int8_t r = WiFi.RSSI(i);
        if (dup >= 0) { if (r > tmp[dup].rssi) tmp[dup].rssi = r; continue; }
        if (cnt >= MAX_SCAN) break;
        strlcpy(tmp[cnt].ssid, s.c_str(), sizeof tmp[cnt].ssid);
        tmp[cnt].rssi = r;
        tmp[cnt].open = (WiFi.encryptionType(i) == WIFI_AUTH_OPEN);
        tmp[cnt].saved = false;
        cnt++;
      }
      for (int a = 0; a < cnt; a++)                              // strongest first
        for (int b = a + 1; b < cnt; b++)
          if (tmp[b].rssi > tmp[a].rssi) { ScanItem t = tmp[a]; tmp[a] = tmp[b]; tmp[b] = t; }
      WiFi.scanDelete();
      memcpy(stage, tmp, sizeof(ScanItem) * cnt);
      nStage = (n < 0) ? -1 : cnt;
      scanFresh = true; scanRunning = false;
    }
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

void startScan() {
  if (scanReq || scanRunning || st == St::CONNECT) return;      // a scan would disturb a connection attempt
  scanReq = true; scanStartMs = millis();
}
bool scanning() { return scanReq || scanRunning; }
int  scanCount() { return nScan; }
const ScanItem& scanItem(int i) { return scanList[(i >= 0 && i < nScan) ? i : 0]; }

// ── connecting ──
static void beginConnect(const Saved& s, const char* why) {
  pending = s;
  WiFi.disconnect();
  WiFi.begin(s.ssid, s.pass);
  st = St::CONNECT; connectStart = millis();
  snprintf(msg, sizeof msg, "connecting %s...", s.ssid);
  Serial.printf("[wifi] connecting to '%s' (%s)\n", s.ssid, why);
}

static char badSsid[2][33];                                    // networks left because they had no internet; avoided for 10 minutes
static uint32_t badUntil[2];
static int badNext = 0;
static bool isBad(const char* ssid, uint32_t now) {
  for (int i = 0; i < 2; i++) if (badSsid[i][0] && !strcmp(badSsid[i], ssid) && (int32_t)(badUntil[i] - now) > 0) return true;
  return false;
}
void reportInternet(bool ok, uint32_t badMs) {
  if (ok || st != St::CONNECTED || badMs < 75000UL) return;
  const uint32_t now = millis();
  bool other = false;
  for (int i = 0; i < nScan; i++) if (scanList[i].saved && strcmp(scanList[i].ssid, pending.ssid) != 0 && !isBad(scanList[i].ssid, now)) other = true;
  if (!other) {                                                // the list may be old: look again, but not too often
    static uint32_t lastScan = 0;
    if (!scanning() && now - lastScan > 60000UL) { lastScan = now; startScan(); }
    return;
  }
  strlcpy(badSsid[badNext], pending.ssid, sizeof badSsid[0]); badUntil[badNext] = now + 600000UL; badNext ^= 1;
  Serial.printf("[wifi] no internet behind '%s': trying another saved network\n", pending.ssid);
  snprintf(msg, sizeof msg, "no internet on %s, trying another", pending.ssid);
  WiFi.disconnect(); st = St::WAIT; retryAt = now;
}

static void buildCandidates() {                                // saved networks seen in the last scan, strongest first
  nCand = 0; candIdx = 0;
  for (int i = 0; i < nScan; i++) {
    int k = findSaved(scanList[i].ssid);
    if (k >= 0 && nCand < MAX_SAVED && !isBad(scanList[i].ssid, millis())) cand[nCand++] = k;
  }
  if (nCand == 0) for (int i = 0; i < nScan; i++) { int k = findSaved(scanList[i].ssid); if (k >= 0 && nCand < MAX_SAVED) cand[nCand++] = k; }   // all are bad: try them anyway
}

void connectTo(const char* ssid, const char* pass) {
  Saved s; strlcpy(s.ssid, ssid, sizeof s.ssid);
  if (pass == nullptr) {
    int k = findSaved(ssid);
    if (k < 0) { snprintf(msg, sizeof msg, "no saved password for %s", ssid); return; }
    strlcpy(s.pass, nets[k].pass, sizeof s.pass);
  } else strlcpy(s.pass, pass, sizeof s.pass);
  if (scanning()) esp_wifi_scan_stop();                        // abort a scan in progress; the scan task returns by itself
  autoMode = false; pendingSave = true;
  beginConnect(s, "manual");
}

// ── setup access point ──
static const IPAddress AP_IP(192, 168, 50, 1);                 // not 192.168.4.x: that is what most home routers use
static bool apOn = false, apForced = false;
static char apSsidBuf[24] = "", apPassBuf[12] = "";
static uint32_t downSince = 0, upSince = 0;
static DNSServer dns;
static void apPrepare() {
  if (apSsidBuf[0]) return;
  uint8_t mac[6]; WiFi.macAddress(mac);
  snprintf(apSsidBuf, sizeof apSsidBuf, "SuperSpot-%02X%02X", mac[4], mac[5]);
  String p = prefs.getString("appass", "");
  if (p.length() != 8) {                                       // made once, kept: 8 characters without look-alikes
    static const char A[] = "abcdefghjkmnpqrstuvwxyz23456789"; char b[9];
    for (int i = 0; i < 8; i++) b[i] = A[esp_random() % (sizeof A - 1)];
    b[8] = 0; p = b; prefs.putString("appass", p);
  }
  strlcpy(apPassBuf, p.c_str(), sizeof apPassBuf);
}
void apNewPass() {                                              // a fresh setup-network password (the old one stops working)
  prefs.remove("appass"); apSsidBuf[0] = 0; apPassBuf[0] = 0; apPrepare();
  if (apOn) { WiFi.softAP(apSsidBuf, apPassBuf, 1, 0, 4); }      // clients using the old password are dropped
  Serial.println("[wifi] new setup-network password made");
}
static void apStart(bool forced) {
  apForced = apForced || forced;
  if (apOn) return;
  apPrepare();
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAPConfig(AP_IP, AP_IP, IPAddress(255, 255, 255, 0));
  const bool apOk = WiFi.softAP(apSsidBuf, apPassBuf, 1, 0, 4);
  dns.start(53, "*", AP_IP);
  apOn = true;
  Serial.printf("[wifi] setup network on: %s, page http://192.168.50.1/\n", apSsidBuf);
}
static void apStop() {
  if (!apOn) return;
  dns.stop(); WiFi.softAPdisconnect(true); WiFi.mode(WIFI_STA);
  apOn = false; apForced = false;
  Serial.println("[wifi] setup network off");
}
bool apActive() { return apOn; }
const char* apSsid() { apPrepare(); return apSsidBuf; }
const char* apPass() { apPrepare(); return apPassBuf; }
IPAddress apIp() { return AP_IP; }
int apClients() { return apOn ? WiFi.softAPgetStationNum() : 0; }
void apSet(bool on) { if (on) apStart(true); else apStop(); }

void begin() {
  prefs.begin("wifi", false);
  WiFi.persistent(false);                                      // do not let the SDK rewrite its own config on every begin()
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(false);                                // this manager owns reconnecting
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);                   // with several access points of the same name (mesh), the default joins
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);               // the first one heard; join the strongest instead
  WiFi.setSleep(false);                                        // power save adds latency to the reflector traffic
  WiFi.setHostname(devname::host("superspotx").c_str());
  load();
  xTaskCreatePinnedToCore(scanTaskFn, "wifiscan", 4096, nullptr, 1, nullptr, 0);
  st = St::WAIT; retryAt = millis();
  snprintf(msg, sizeof msg, "%d saved network(s)", nNets);
}

void service(uint32_t now) {
  if (apOn) dns.processNextRequest();
  {                                                            // the setup network comes up by itself when nothing known is reachable
    const bool up = connected();
    if (up) { downSince = 0; if (!upSince) upSince = now; } else { upSince = 0; if (!downSince) downSince = now; }
    if (!apOn && !up && downSince && now - downSince > (nNets ? 45000UL : 8000UL)) apStart(false);
    if (apOn && !apForced && up && upSince && now - upSince > 30000 && WiFi.softAPgetStationNum() == 0) apStop();
  }
  if (scanFresh) {                                             // a finished scan: take over the staged result (main task only)
    scanFresh = false;
    if (nStage >= 0) {
      memcpy(scanList, stage, sizeof(ScanItem) * nStage);
      nScan = nStage;
      for (int i = 0; i < nScan; i++) scanList[i].saved = isSaved(scanList[i].ssid);
    }
    Serial.printf("[wifi] scan: %d network(s) in %lu ms%s\n", nStage < 0 ? 0 : nStage, (unsigned long)(now - scanStartMs), nStage < 0 ? " (scan failed, kept old list)" : "");
  }

  switch (st) {
    case St::WAIT:
      if ((int32_t)(now - retryAt) >= 0 && !scanning()) {
        if (nNets == 0) { snprintf(msg, sizeof msg, "no saved networks: use the WiFi page"); retryAt = now + 10000; break; }
        startScan(); st = St::SCAN;
        snprintf(msg, sizeof msg, "scanning...");
      }
      break;

    case St::SCAN:
      if (!scanning()) {                                       // results are in
        buildCandidates();
        if (nCand == 0) { st = St::WAIT; retryAt = now + 8000; snprintf(msg, sizeof msg, "no known network in range"); Serial.println("[wifi] no known network in range"); }
        else beginConnect(nets[cand[candIdx]], "auto");
      }
      break;

    case St::CONNECT: {
      wl_status_t s = WiFi.status();
      if (s == WL_CONNECTED) {
        st = St::CONNECTED; fastTry = false;
        if (pendingSave) { promote(pending.ssid, pending.pass); pendingSave = false; }
        else if (findSaved(pending.ssid) > 0) promote(pending.ssid, pending.pass);         // most recently used first
        autoMode = true;
        snprintf(msg, sizeof msg, "connected: %s", pending.ssid);
        Serial.printf("[wifi] connected to '%s' ip=%s rssi=%d\n", pending.ssid, WiFi.localIP().toString().c_str(), WiFi.RSSI());
      } else if (fastTry && now - connectStart > FAST_TIMEOUT_MS) {      // the last network did not answer: do the full scan
        Serial.printf("[wifi] fast rejoin of '%s' failed, scanning\n", pending.ssid);
        fastTry = false; WiFi.disconnect(); st = St::WAIT; retryAt = now;
      } else if (now - connectStart > CONNECT_TIMEOUT_MS || (!autoMode && s == WL_CONNECT_FAILED)) {
        Serial.printf("[wifi] failed to connect to '%s' (status %d)\n", pending.ssid, (int)s);
        WiFi.disconnect();
        if (!autoMode) {
          snprintf(msg, sizeof msg, "failed: %s (wrong password?)", pending.ssid);
          pendingSave = false; autoMode = true; st = St::WAIT; retryAt = now + 1500;    // fall back to the saved networks
        } else if (++candIdx < nCand) beginConnect(nets[cand[candIdx]], "auto, next");
        else { st = St::WAIT; retryAt = now + 5000; snprintf(msg, sizeof msg, "could not connect, retrying"); }
      }
      break;
    }

    case St::CONNECTED:
      if (WiFi.status() != WL_CONNECTED) {
        Serial.println("[wifi] link lost, searching");
        snprintf(msg, sizeof msg, "link lost, searching...");
        st = St::WAIT; retryAt = now + 2000;
        if (nNets > 0 && !isBad(nets[0].ssid, now)) { fastTry = true; beginConnect(nets[0], "fast rejoin"); }   // most recently used network first, no scan
      }
      break;
  }
}

}  // namespace wifimgr
