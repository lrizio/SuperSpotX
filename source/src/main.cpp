// SuperSpotX (SuperSpot4 on the Waveshare ESP32-S3-Touch-LCD-5): MMDVM_HS_HAT modem + D-STAR echo + Wi-Fi manager + LVGL touch UI. See DESIGN.md.
#include <Arduino.h>
#include <Preferences.h>
#include <WiFi.h>
#include <esp_system.h>
#include <esp_heap_caps.h>
#include "config.h"
#include "hw/display.h"
#include "ui/ui.h"
#include "modem/mmdvm.h"
#include "modem/boottest.h"
#include "dstar/echo.h"
#include "dmr/dmr_lc.h"
#include "dmr/dmr_net.h"
#include "dmr/dmr_voice.h"
#include "dmr/dmr_db.h"
#include "dstar/dextra.h"
#include "ysf/ysf_net.h"
#include "dv/dv_link.h"
#include "hostdb.h"
#include "web/webui.h"
#include "app.h"
#include "calib.h"
#include "net/wifi_mgr.h"
#include "net/health.h"
#include "presets.h"
#include "screen.h"
#include "profiles.h"
#include "calllog.h"
#include <esp_task_wdt.h>
#include "logtee.h"            // LAST include: from here on Serial is the logging tee (browser log viewer)
SET_LOOP_TASK_STACK_SIZE(10 * 1024);            // the web server, JSON and TLS-free but deep call chains need more than the default 8 KB

// Which mode the modem listens for. DECISION (user, 2026-11-20): one RF mode at a time, D-STAR by default, YSF selectable; the
// choice is saved and restored at boot. (0 = both is kept for test use via serial 'b' only: scanning two modes loses headers.)
static Preferences prefs;
static int modeSel = 1;                      // 1 D-STAR (default), 2 YSF, 3 DMR, 4 P25, 5 NXDN, 6 M17, 0 = D-STAR+YSF (test only)
static const char* MODE_NAMES[] = { "D-STAR + YSF (scanning, test only)", "D-STAR", "YSF", "DMR", "P25", "NXDN", "M17" };
static void setModeFlags(int sel) {
  mmdvm::RfConfig& c = mmdvm::config();
  c.dstar = (sel == 0 || sel == 1);
  c.ysf   = (sel == 0 || sel == 2);
  c.dmr   = (sel == 3);
  c.p25   = (sel == 4);
  c.nxdn  = (sel == 5);
  c.m17   = (sel == 6);
}
// Frequency offset (crystal correction) per mode: YSF (C4FM) needs it, so it has its own saved value (default -475 Hz);
// D-STAR and DMR share another saved value that defaults to 0.
// Every mode has its own saved offset (RADIO > CALIBRATE finds it); until saved, DMR, P25 and M17 follow the D-STAR value.
static const char* offKey(int sel) { return sel == 2 ? "rxoff" : sel == 3 ? "rxoffd" : sel == 4 ? "rxoffp" : sel == 5 ? "rxoffn" : sel == 6 ? "rxoffm" : "rxoffo"; }
static int offsetFor(int sel) { return sel == 2 ? prefs.getInt("rxoff", -475) : sel == 5 ? prefs.getInt("rxoffn", 175) : prefs.getInt(offKey(sel), prefs.getInt("rxoffo", 0)); }   // NXDN: +175 Hz found by sweeping a real radio (good frames from +100 to +250, errors at 0, nothing at +500)
// Only the current mode keeps a link: a link left behind in another mode would go on adding its calls to HEARD (user, 2026-11-29).
// Each mode still remembers its reflector; LINK reconnects it. sel 0 (D-STAR + YSF test mode) keeps both of those.
static void dropOtherLinks(int sel) {
  if (sel != 0 && sel != 1 && dextra::wanted()) dextra::unlink();
  if (sel != 0 && sel != 2 && ysfnet::wanted()) ysfnet::unlink();
  if (sel != 3 && dmrnet::enabled()) dmrnet::enable(false);
  for (int s = dv::SEL_P25; s <= dv::SEL_M17; s++) if (s != sel && dv::forSel(s)->wanted()) dv::forSel(s)->unlink();
}
static void applyModeSel(int sel) {
  modeSel = sel;
  dropOtherLinks(sel);
  setModeFlags(sel);
  mmdvm::config().rxOffsetHz = mmdvm::config().txOffsetHz = offsetFor(sel);
  if (sel != 0) prefs.putUChar("mode", sel);
  Serial.printf("[ui] mode: %s\n", MODE_NAMES[sel]);
  mmdvm::startConfig();
}

// ── bridge for the web UI (app.h) ──
static char resetWhy[40] = "unknown";
static uint32_t bootCount = 0;
void appSetMode(int sel) { applyModeSel(sel); }
int  appModeSel() { return modeSel; }
void appSetOffset(long hz) {                                   // saved for the current mode (YSF has its own value)
  mmdvm::config().rxOffsetHz = mmdvm::config().txOffsetHz = hz; prefs.putInt(offKey(modeSel), (int)hz);
  Serial.printf("[modem] frequency offset %+ld Hz saved for %s\n", hz, MODE_NAMES[modeSel]); mmdvm::startConfig();
}
static bool freqPending = false; static uint32_t freqPrev = 0, freqNew = 0; static char freqMsg[80] = "";
uint32_t appFrequencyHz() { return mmdvm::config().rxHz; }
const char* appFreqMessage() { return freqMsg; }
bool appSetFrequencyMHz(double mhz) {
  if (!(mhz >= 100.0 && mhz <= 999.999)) { snprintf(freqMsg, sizeof freqMsg, "frequency must be 100 to 999.999 MHz"); return false; }
  if (freqPending) { snprintf(freqMsg, sizeof freqMsg, "wait: the modem is still changing frequency"); return false; }
  mmdvm::RfConfig& c = mmdvm::config();
  freqPrev = c.rxHz; freqNew = (uint32_t)(mhz * 1e6 + 0.5);
  if (freqNew == freqPrev) { snprintf(freqMsg, sizeof freqMsg, "already on %.4f MHz", mhz); return true; }
  c.rxHz = c.txHz = freqNew; freqPending = true;
  snprintf(freqMsg, sizeof freqMsg, "changing to %.4f MHz ...", freqNew / 1e6);
  Serial.printf("[modem] frequency change to %lu Hz requested\n", (unsigned long)freqNew);
  mmdvm::startConfig();
  return true;
}
static void freqService() {                                   // called from loop: finish or undo a frequency change
  if (!freqPending) return;
  const mmdvm::CfgState cs = mmdvm::info().cfg;
  if (cs == mmdvm::CfgState::DONE) {
    freqPending = false; prefs.putUInt("freq", freqNew);
    snprintf(freqMsg, sizeof freqMsg, "frequency set to %.4f MHz", freqNew / 1e6);
    Serial.printf("[modem] frequency %lu Hz accepted and saved\n", (unsigned long)freqNew);
  } else if (cs == mmdvm::CfgState::FAILED) {
    mmdvm::RfConfig& c = mmdvm::config(); c.rxHz = c.txHz = freqPrev; freqPending = false;
    snprintf(freqMsg, sizeof freqMsg, "modem refused %.4f MHz; back on %.4f MHz", freqNew / 1e6, freqPrev / 1e6);
    Serial.printf("[modem] frequency %lu Hz REFUSED, restoring %lu Hz\n", (unsigned long)freqNew, (unsigned long)freqPrev);
    mmdvm::startConfig();
  }
}
bool appButtonTextDark() {
  static int cached = -1;
  if (cached < 0) { Preferences p; p.begin("hotspot", true); cached = p.getBool("btndark", true) ? 1 : 0; p.end(); }
  return cached == 1;
}
void appSetButtonText(bool dark) { prefs.putBool("btndark", dark); Serial.printf("[ui] button text %s, restarting\n", dark ? "dark" : "white"); delay(400); ESP.restart(); }
int appPowerPct() { return mmdvm::config().powerPct; }
bool appSetPowerPct(int pct) {
  if (pct < 1) pct = 1; if (pct > 100) pct = 100;
  mmdvm::config().powerPct = (uint8_t)pct; prefs.putUChar("pwr", (uint8_t)pct);
  Serial.printf("[modem] transmit power %d%% saved\n", pct);
  mmdvm::startConfig();
  return true;
}
bool appApplyPreset(int i) {
  if (i < 0 || i >= presets::count()) return false;
  const presets::Preset p = presets::get(i);
  mmdvm::RfConfig& c = mmdvm::config();
  const bool sameFreq = (p.hz == c.rxHz);
  c.powerPct = p.pwr; prefs.putUChar("pwr", p.pwr);
  Serial.printf("[presets] using '%s'\n", p.name);
  const bool ok = appSetFrequencyMHz(p.hz / 1e6);
  if (sameFreq) mmdvm::startConfig();                              // only the power changed: send it
  return ok;
}
bool appCaptureProfile(const char* name, bool bindNet) {
  profiles::Profile p; memset(&p, 0, sizeof p);
  strlcpy(p.name, name ? name : "", sizeof p.name);
  p.mode = modeSel == 0 ? 1 : modeSel; p.hz = mmdvm::config().rxHz; p.pwr = mmdvm::config().powerPct;
  if (p.mode == 1) { if (dextra::wanted() && dextra::name()[0]) snprintf(p.link, sizeof p.link, "%s%c", dextra::name(), dextra::module()); }
  else if (p.mode == 2) { if (ysfnet::wanted() && ysfnet::recentCount() > 0) strlcpy(p.link, ysfnet::recentCode(0), sizeof p.link); }
  else if (p.mode == 3) { if (dmrnet::enabled()) strlcpy(p.link, "NET", sizeof p.link); }
  else if (dv::Link* l = dv::forSel(p.mode)) { if (l->wanted()) strlcpy(p.link, l->selection(), sizeof p.link); }
  if (bindNet && wifimgr::connected()) strlcpy(p.ssid, wifimgr::ssid().c_str(), sizeof p.ssid);
  else { for (int i = 0; i < profiles::count(); i++) if (!strcasecmp(profiles::get(i).name, p.name)) strlcpy(p.ssid, profiles::get(i).ssid, sizeof p.ssid); }
  return profiles::save(p);
}
bool appApplyProfile(int i) {
  if (i < 0 || i >= profiles::count()) return false;
  const profiles::Profile p = profiles::get(i);
  Serial.printf("[profiles] applying '%s'\n", p.name);
  dextra::unlink(); ysfnet::unlink(); dmrnet::enable(false); dv::unlinkAll();
  if (modeSel != p.mode) applyModeSel(p.mode);
  mmdvm::config().powerPct = p.pwr; prefs.putUChar("pwr", p.pwr);
  if (p.hz != mmdvm::config().rxHz) appSetFrequencyMHz(p.hz / 1e6); else mmdvm::startConfig();
  if (p.mode == 1 && strlen(p.link) >= 7) { char nm[8]; strlcpy(nm, p.link, 7); dextra::select(nm, p.link[6]); dextra::link(nm, p.link[6]); }
  else if (p.mode == 2 && p.link[0]) { ysfnet::setProto(p.link[0] == 'F'); if (ysfnet::selectText(p.link + 1)) ysfnet::link(); }
  else if (p.mode == 3 && !strcmp(p.link, "NET")) dmrnet::enable(true);
  else if (dv::Link* l = dv::forSel(p.mode)) { if (p.link[0] && l->selectText(p.link)) l->link(); }
  return true;
}
bool appLinkVia(int mode, const char* via) {            // the reflector a call came from: switch to its mode and link it
  if (!via || !via[0]) return false;
  if (mode == 1) {                                                      // "REF030 C"
    char nm[16]; strlcpy(nm, via, sizeof nm); char* sp = strchr(nm, ' '); char md = 0;
    if (sp) { md = sp[1]; *sp = 0; } else { const size_t n = strlen(nm); if (n >= 7) { md = nm[n - 1]; nm[n - 1] = 0; } }
    if (!nm[0] || !md) return false;
    if (modeSel != 1) applyModeSel(1);
    ysfnet::unlink(); dmrnet::enable(false); dv::unlinkAll();
    if (!dextra::select(nm, md)) return false;
    return dextra::link(nm, md);
  }
  if (mode == 2) {                                                      // "00006 NAME" or "FCS001-01"
    if (modeSel != 2) applyModeSel(2);
    dextra::unlink(); dmrnet::enable(false); dv::unlinkAll();
    char t[24]; strlcpy(t, via, sizeof t);
    const bool fcs = !strncasecmp(t, "FCS", 3);
    char* sp = strchr(t, ' '); if (sp) *sp = 0;
    ysfnet::setProto(fcs);
    if (!ysfnet::selectText(fcs ? t + 3 : t)) return false;
    return ysfnet::link();
  }
  if (dv::Link* l = dv::forSel(mode)) {                                 // "5057 VK7 TAS" (P25 / NXDN) or "M17-VK7 C"
    if (!strncmp(via, "TG ", 3)) via += 3;                              // a custom address
    char t[48]; strlcpy(t, via, sizeof t);
    if (mode != 6) { char* sp = strchr(t, ' '); if (sp) *sp = 0; }
    if (modeSel != mode) applyModeSel(mode);
    dextra::unlink(); ysfnet::unlink(); dmrnet::enable(false); dv::unlinkAll();
    return l->selectText(t) && l->link();
  }
  return false;
}
const char* appResetReason() { return resetWhy; }
uint32_t appBootCount() { return bootCount; }

// Execute one command posted by the touch UI (runs in the main loop, never in the LVGL task).
static bool ysfMode() { const mmdvm::RfConfig& c = mmdvm::config(); return c.ysf && !c.dstar && !c.dmr; }
static void toggleReflector() {                                          // LINK / UNLINK button
  if (dv::Link* l = dv::active()) { if (l->wanted()) l->unlink(); else l->link(); return; }
  if (mmdvm::config().dmr) { dmrnet::enable(!dmrnet::enabled()); return; }
  if (ysfMode()) { if (ysfnet::wanted()) ysfnet::unlink(); else ysfnet::link(); return; }
  if (dextra::wanted()) dextra::unlink();
  else if (dextra::name()[0]) dextra::link(dextra::name(), dextra::module());
}

// the reflector buttons in P25 / NXDN / M17 mode
static bool runDvCommand(dv::Link& l, const ui::Command& c) {
  const bool was = l.wanted();
  switch (c.cmd) {
    case ui::Cmd::REF_SELECT_TEXT: case ui::Cmd::REF_PICK: if (l.selectText(c.a) && was) l.link(); return true;
    case ui::Cmd::REF_MODULE:
      if (l.modeSel() != dv::SEL_M17) return true;
      if (c.a[0]) { char t[56]; strlcpy(t, l.selection(), sizeof t); const size_t n = strlen(t); if (n > 2) { t[n - 1] = toupper((unsigned char)c.a[0]); if (l.selectText(t) && was) l.link(); } }
      else { l.cycleModule(); if (was) l.link(); }
      return true;
    case ui::Cmd::REF_PROTO: return true;                                // these modes have one protocol each
    case ui::Cmd::REF_LINK: case ui::Cmd::NET_TOGGLE: toggleReflector(); return true;
    default: return false;
  }
}

static void runCommand(const ui::Command& c) {
  if (dv::Link* l = dv::active()) if (runDvCommand(*l, c)) return;
  switch (c.cmd) {
    case ui::Cmd::MODEM_CONFIG:   mmdvm::startConfig(); break;
    case ui::Cmd::MODEM_RESET:    mmdvm::clearInfo(); mmdvm::resetModem(); Serial.println("[modem] reset"); break;
    case ui::Cmd::REPLAY:         echo::replayLast(); break;
    case ui::Cmd::MODE_SET:       { const int m = atoi(c.a); if (m >= 1 && m <= 6 && m != modeSel) applyModeSel(m); } break;   // from the mode list; the mode in use is left alone
    case ui::Cmd::ARM_TOGGLE:     echo::arm(!echo::armed()); break;
    case ui::Cmd::CLEAR_COUNTERS: mmdvm::clearCounters(); break;
    case ui::Cmd::WIFI_SCAN:      wifimgr::startScan(); break;
    case ui::Cmd::WIFI_CONNECT_SAVED: wifimgr::connectTo(c.a, nullptr); break;
    case ui::Cmd::WIFI_CONNECT_NEW:   wifimgr::connectTo(c.a, c.b); break;
    case ui::Cmd::WIFI_FORGET:    wifimgr::forget(c.a); break;
    case ui::Cmd::NET_TOGGLE:     if (mmdvm::config().dmr) dmrnet::enable(!dmrnet::enabled()); else toggleReflector(); break;
    case ui::Cmd::REF_SELECT_TEXT: if (mmdvm::config().dmr) { char* e = nullptr; const unsigned long tg = strtoul(c.a, &e, 10); if (c.a[0] && e && !*e && tg) dmrnet::setTalkgroup(tg); break; } if (ysfMode()) { const bool was = ysfnet::wanted(); if (ysfnet::selectText(c.a) && was) ysfnet::link(); break; } { const bool was = dextra::wanted(); if (dextra::selectText(c.a) && was) dextra::link(dextra::name(), dextra::module()); } break;
    case ui::Cmd::REF_PICK:       if (mmdvm::config().dmr) { dmrnet::setTalkgroup(strtoul(c.a, nullptr, 10)); break; } if (ysfMode()) { const bool was = ysfnet::wanted(); if (ysfnet::pick(c.a) && was) ysfnet::link(); break; } { const bool was = dextra::wanted(); if (strlen(c.a) >= 8 && dextra::select(String(c.a).substring(0, 6).c_str(), c.a[7]) && was) dextra::link(dextra::name(), dextra::module()); } break;
    case ui::Cmd::REF_MODULE:     if (ysfMode()) { const bool was = ysfnet::wanted(); ysfnet::cycleRoom(); if (was) ysfnet::link(); break; } { const bool was = dextra::wanted(); if (c.a[0]) dextra::setModule(c.a[0]); else dextra::cycleModule(); if (was) dextra::link(dextra::name(), dextra::module()); } break;
    case ui::Cmd::REF_LINK:       toggleReflector(); break;
    case ui::Cmd::WIFI_AP:        wifimgr::apSet(!wifimgr::apActive()); break;
    case ui::Cmd::PRESET_USE:     appApplyPreset(atoi(c.a)); break;
    case ui::Cmd::PRESET_SAVE:    presets::save(c.a, mmdvm::config().rxHz, mmdvm::config().powerPct); break;
    case ui::Cmd::PRESET_DEL:     presets::remove(atoi(c.a)); break;
    case ui::Cmd::POWER_DELTA:    appSetPowerPct(mmdvm::config().powerPct + atoi(c.a)); break;
    case ui::Cmd::HEARD_LINK:     { const char* v = strchr(c.a, ' '); if (v) appLinkVia(atoi(c.a), v + 1); } break;
    case ui::Cmd::PROFILE_USE:    appApplyProfile(atoi(c.a)); break;
    case ui::Cmd::PROFILE_SAVE:   appCaptureProfile(c.a, false); break;
    case ui::Cmd::PROFILE_DEL:    profiles::remove(atoi(c.a)); break;
    case ui::Cmd::PROFILE_BIND:   { const int i = atoi(c.a); if (i >= 0 && i < profiles::count()) profiles::bind(i, profiles::get(i).ssid[0] ? "" : wifimgr::ssid().c_str()); } break;
    case ui::Cmd::SCREEN_DAY_DELTA: screen::setDay(screen::day() + atoi(c.a)); break;
    case ui::Cmd::SCREEN_NIGHT:   screen::setNightOn(!screen::nightOn()); break;
    case ui::Cmd::SCREEN_ALERT:   screen::setAlertOn(!screen::alertOn()); break;
    case ui::Cmd::HOSTS_UPDATE:   Serial.println(hostdb::startUpdate() ? "[hostdb] update started (touch screen)" : "[hostdb] cannot start (busy / no Wi-Fi)"); break;
    case ui::Cmd::SCREEN_IDLE:    screen::setIdleS(screen::nextIdle(screen::idleS())); break;
    case ui::Cmd::SET_FREQ:       appSetFrequencyMHz(atof(c.a)); break;
    case ui::Cmd::REF_PROTO:      if (mmdvm::config().dmr) { dmrnet::setTalkgroup(0); break; } if (ysfMode()) { const bool was = ysfnet::wanted(); ysfnet::cycleProto(); if (was) ysfnet::link(); break; } { const bool was = dextra::wanted(); dextra::cycleProto(); if (was) dextra::link(dextra::name(), dextra::module()); } break;                 // connect to / leave the DMR network
    default: break;
  }
}

// Screenshot over USB serial (run-length encoded RGB565, see ShackClockV43/tools/screenshot.py): 'S'
static void sendScreenshot() {
  LogOut.raw(true);
  const int w = LCD_W, h = LCD_H;
  const size_t n = (size_t)w * h;
  uint16_t* copy = displayGrabFrame();
  if (!copy) { LogOut.raw(false); Serial.println("SHOT ERR nomem"); return; }
  size_t runs = 0;
  for (size_t i = 0; i < n;) { size_t j = i + 1; while (j < n && copy[j] == copy[i] && j - i < 65535) j++; runs++; i = j; }
  Serial.printf("SHOT %d %d %u\n", w, h, (unsigned)runs);
  uint8_t out[256]; size_t o = 0;
  for (size_t i = 0; i < n;) {
    size_t j = i + 1; while (j < n && copy[j] == copy[i] && j - i < 65535) j++;
    const uint16_t cnt = j - i, col = copy[i];
    out[o++] = cnt & 0xFF; out[o++] = cnt >> 8; out[o++] = col & 0xFF; out[o++] = col >> 8;
    if (o == sizeof out) { Serial.write(out, o); o = 0; }
    i = j;
  }
  if (o) Serial.write(out, o);
  Serial.print("\nEND\n");
  LogOut.raw(false);
  free(copy);
}

void setup() {
  heap_caps_malloc_extmem_enable(96);                                    // allocations of 96 bytes and up go to PSRAM first: internal RAM is scarce (Wi-Fi, display bounce buffers)
  Serial.begin(115200);
  {                                                                     // hardware watchdog: a main loop that stops for 30 s restarts the unit
    esp_task_wdt_config_t wc; wc.timeout_ms = 30000; wc.idle_core_mask = 0; wc.trigger_panic = true;
    if (esp_task_wdt_init(&wc) != ESP_OK) esp_task_wdt_reconfigure(&wc);
    esp_task_wdt_add(nullptr);
  }
  delay(300);
#ifdef BOARD_VIEWE50
  Serial.printf("\nSuperSpotX v%s on the VIEWE UEDX80480050E-WB-B\n", FW_VERSION);
#else
  Serial.printf("\nSuperSpotX v%s on the Waveshare ESP32-S3-Touch-LCD-5\n", FW_VERSION);
#endif

  calllog::begin();                                                     // call history in flash
  profiles::begin();                                                    // station profiles (flash)
  presets::begin();                                                     // frequency presets (flash)
  displayInit();
  screen::begin();                                                      // brightness levels (flash)
  ui::init();
  dmrlc::selfTest();                                                    // decode a real captured DMR superframe: PASS / FAIL on the console

  prefs.begin("hotspot", false);
  {                                                                     // why did we (re)start? POWERON = supply dropped, BROWNOUT = dip
    const esp_reset_reason_t rr = esp_reset_reason();
    const char* why = rr == ESP_RST_POWERON ? "power-on or USB reset line" : rr == ESP_RST_BROWNOUT ? "BROWNOUT (supply dip)" :
                      rr == ESP_RST_SW ? "software reset" : rr == ESP_RST_PANIC ? "CRASH (panic)" : rr == ESP_RST_TASK_WDT ? "task watchdog" :
                      rr == ESP_RST_INT_WDT ? "interrupt watchdog" : rr == ESP_RST_EXT ? "reset pin/button" : rr == ESP_RST_DEEPSLEEP ? "deep sleep" : "other";
    const uint32_t boots = prefs.getUInt("boots", 0) + 1;
    prefs.putUInt("boots", boots);
    Serial.printf("Reset reason: %s, boot #%lu\n", why, (unsigned long)boots);
    ui::setBootInfo(why, boots); strlcpy(resetWhy, why, sizeof resetWhy); bootCount = boots;
  }
  modeSel = prefs.getUChar("mode", 1);                                  // saved mode, D-STAR by default
  if (modeSel < 1 || modeSel > 6) modeSel = 1;
#ifdef DMR_TEST_HOST
  modeSel = 3;                                                          // bench build: DMR, not saved
#endif
  mmdvm::RfConfig& c = mmdvm::config();
  c.rxHz = c.txHz = prefs.getUInt("freq", RF_RX_HZ); c.powerPct = prefs.getUChar("pwr", RF_POWER_PCT);            // saved frequency (touch screen / browser), else the config.h default
  c.rxOffsetHz = c.txOffsetHz = offsetFor(modeSel);              // crystal error compensation found with the YSF sweep     // other fields keep their struct defaults
  setModeFlags(modeSel);
  Serial.printf("Mode at boot: %s\n", MODE_NAMES[modeSel]);
  mmdvm::begin(PIN_MODEM_RX, PIN_MODEM_TX, PIN_MODEM_RST, MODEM_BAUD);
  mmdvm::resetModem();
  delay(300);
  wifimgr::begin();
  health::begin();                                                      // internet / latency / captive-portal checks
  hostdb::begin();                                                      // reflector lists: downloaded ones from flash, else built-in
  dmrdb::begin();                                                       // DMR ID -> callsign table (flash partition)
  webui::begin();                                                       // browser UI on port 80
  ysfnet::begin();                                                      // saved YSF/FCS reflector (not linked until the user asks)
  dextra::begin();                                                      // saved reflector (not linked until the user asks)
  dv::beginAll();                                                       // saved P25 / NXDN / M17 reflectors
  dmrnet::begin();                                                      // DMR network target from dmr_secrets.h; stays DISABLED until the user enables it
  dropOtherLinks(modeSel);                                              // links saved by older versions for other modes
#ifdef DMR_TEST_HOST
  dmrnet::enable(true);                                                 // bench build: connect to the fake master at once
#endif
}

void loop() {
  esp_task_wdt_reset();
  static uint32_t lastPoll = 0, lastLog = 0, lastLoopStart = 0, maxGap = 0;
  static bool printScan = false;
  uint32_t now = millis();
  if (lastLoopStart && now - lastLoopStart > maxGap) maxGap = now - lastLoopStart;     // longest time between two loop iterations
  lastLoopStart = now;

  mmdvm::poll();
  mmdvm::service(now);
  echo::service(now);
  wifimgr::service(now);
  health::service(now);
  dmrnet::service(now);
  dmrvoice::service(now);
  dextra::service(now);
  hostdb::service(now);
  ysfnet::service(now);
  dv::serviceAll(now);
  calib::service(now);
  webui::service(now);
  screen::service(now);
  {                                                                     // a new call: wake the screen, and write each finished call to the history
    static uint32_t seenMs = 0, lastChange = 0; static mmdvm::Heard pend; static bool have = false, logged = true;
    const mmdvm::Info& mi = mmdvm::info();
    auto stamp = [&](const mmdvm::Heard& h) -> uint32_t { const time_t t = time(nullptr); return t > 1700000000 ? (uint32_t)t - (now - h.ms) / 1000 : 0; };
    if (mi.heardCount) {
      const mmdvm::Heard& h = mi.heard[0];
      if (h.ms != seenMs) { if (have && !logged) calllog::add(pend, stamp(pend)); seenMs = h.ms; pend = h; have = true; logged = false; lastChange = now; screen::alert(now); }
      else if (have && (h.frames != pend.frames || h.rssi != pend.rssi)) { pend = h; lastChange = now; }
      else if (have && !logged && now - lastChange > 4000) { calllog::add(pend, stamp(pend)); logged = true; }
    }
  }
  {                                                                     // a network with a bound profile: apply it when the unit joins that network
    static String lastNet; static uint32_t lastP = 0;
    if (now > 8000 && now - lastP >= 2000) {
      lastP = now;
      const String s = wifimgr::connected() ? wifimgr::ssid() : String("");
      if (s != lastNet) { lastNet = s; const int pi = profiles::forSsid(s.c_str()); if (pi >= 0) { Serial.printf("[profiles] joined '%s': profile '%s'\n", s.c_str(), profiles::get(pi).name); appApplyProfile(pi); } }
    }
  }
  {                                                                     // self-protection for an unattended unit (car, hotel)
    static uint32_t lastG = 0, lowSince = 0, noNetSince = 0;
    if (now - lastG >= 1000) {
      lastG = now;
      if (ESP.getFreeHeap() < 12000) { if (!lowSince) lowSince = now; else if (now - lowSince > 45000) { Serial.println("[guard] internal memory very low for 45 s: restarting"); delay(200); ESP.restart(); } } else lowSince = 0;
      if (!wifimgr::connected() && !wifimgr::apActive()) { if (!noNetSince) noNetSince = now; else if (now - noNetSince > 900000UL) { Serial.println("[guard] no Wi-Fi for 15 minutes: restarting"); delay(200); ESP.restart(); } } else noNetSince = 0;
    }
  }
  freqService();

  ui::Command uc;
  while (ui::nextCommand(uc)) runCommand(uc);

  if (printScan && !wifimgr::scanning()) {
    printScan = false;
    for (int i = 0; i < wifimgr::scanCount(); i++) {
      const wifimgr::ScanItem& it = wifimgr::scanItem(i);
      Serial.printf("[wifi]   %2d  %-24s %4d dBm %s%s\n", i, it.ssid, it.rssi, it.open ? "open" : "secured", it.saved ? "  (saved)" : "");
    }
  }

  // USB serial test commands: d/y/b = D-STAR / YSF / both, c = clear counters, r = reconfigure, t = arm/disarm TX, e = replay,
  // s = echo status, h = heard list, w = Wi-Fi status, n = scan, x = bad-network test, S = screenshot, T x y [ms] = tap / hold, P n = page
  while (Serial.available()) {
    char ch = Serial.read();
    if (ch == 'd') applyModeSel(1); else if (ch == 'y') applyModeSel(2); else if (ch == 'b') applyModeSel(0); else if (ch == 'M') applyModeSel(3);
    else if (ch == 'c') mmdvm::clearCounters(); else if (ch == 'r') mmdvm::startConfig();
    else if (ch == 't') echo::arm(!echo::armed());
    else if (ch == 'e') echo::replayLast();
    else if (ch == 's') echo::debugPrint();
    else if (ch == 'S') sendScreenshot();
    else if (ch == 'H') Serial.println(hostdb::startUpdate() ? "[hostdb] update started" : "[hostdb] cannot start (busy / no Wi-Fi)");   // download the reflector lists now
    else if (ch == 'J') hostdb::selfTest();                                       // reflector list status and checks
    else if (ch == 'D') mmdvm::dmrDump();
    else if (ch == 'I') {                                                        // 'I id' = DMR ID -> callsign lookup test
      unsigned long id = Serial.readStringUntil('\n').toInt(); char cs[12];
      if (dmrdb::lookup(id, cs, sizeof cs)) Serial.printf("[dmrdb] %lu = %s\n", id, cs); else Serial.printf("[dmrdb] %lu not found\n", id);
    }
    else if (ch == 'L') {                                                        // 'L XRF757 D' = link to a DExtra reflector module
      String a = Serial.readStringUntil('\n'); a.trim(); char nm[16], md[4] = "D";
      if (sscanf(a.c_str(), "%15s %3s", nm, md) >= 1) dextra::link(nm, md[0]); else Serial.println("[dextra] usage: L XRFnnn M");
    }
    else if (ch == 'U') { dextra::unlink(); ysfnet::unlink(); dv::unlinkAll(); }
    else if (ch >= '4' && ch <= '6') applyModeSel(ch - '0');                       // P25 / NXDN / M17
    else if (ch == 'K') {                                                        // 'K text' = link the P25 / NXDN / M17 mode to a reflector
      String a = Serial.readStringUntil('\n'); a.trim(); dv::Link* l = dv::active();
      if (l && l->selectText(a.c_str())) l->link(); else Serial.println(l ? l->message() : "not in P25 / NXDN / M17 mode");
    }
    else if (ch == 'V') { mmdvm::config().ysfLoDev = !mmdvm::config().ysfLoDev; Serial.printf("[modem] YSF low deviation %s\n", mmdvm::config().ysfLoDev ? "ON" : "off"); mmdvm::startConfig(); }
    else if (ch == 'O') mmdvm::ysfSweep();
    else if (ch == 'Q') boottest::run();                                          // read-only modem bootloader test
    else if (ch == 'R') boottest::dump();                                         // read-only modem firmware backup
    else if (ch == 'G') { String a = Serial.readStringUntil(10); boottest::receive(a.c_str()); }  // 'G size crc32 CHECK|FLASH' = modem firmware from the PC
    else if (ch == 'W') webui::resetLogin();                                       // forget the saved web login
    else if (ch == 'B') appSetButtonText(!appButtonTextDark());                    // toggle white / dark button text (restarts)
    else if (ch == 'f') { double mhz = Serial.readStringUntil('\n').toDouble(); appSetFrequencyMHz(mhz); }                // 'f 145.500' = set the frequency in MHz
    else if (ch == 'X') {                                                        // 'X -500' = set (and save) the modem frequency offset in Hz, RX and TX
      appSetOffset(Serial.readStringUntil('\n').toInt());
    }
    else if (ch == 'Z') {                                                        // 'Z ip port' = YSF test link to a fake reflector
      String a = Serial.readStringUntil('\n'); a.trim(); char ip[24]; unsigned pt = 42000; if (sscanf(a.c_str(), "%23s %u", ip, &pt) >= 1) ysfnet::linkManual(ip, pt);
    }
    else if (ch == 'Y' || ch == 'F') {                                           // 'Y 6' = link YSF reflector 6, 'F 1 5' = link FCS001-05
      String a = Serial.readStringUntil('\n'); a.trim(); ysfnet::setProto(ch == 'F'); if (ysfnet::selectText(a.c_str())) ysfnet::link();
    }
    else if (ch == 'N') {                                                        // 'N' = toggle the DMR network; 'N host port id password' = test target (e.g. the fake master)
      String a = Serial.readStringUntil('\n'); a.trim();
      if (a.length() == 0) dmrnet::enable(!dmrnet::enabled());
      else {
        char host[64], pw[65]; unsigned port = 0; unsigned long id = 0;
        if (sscanf(a.c_str(), "%63s %u %lu %64s", host, &port, &id, pw) == 4) { dmrnet::enable(false); dmrnet::setTarget(host, port, id, pw, "TS2_1=505", "TEST master"); dmrnet::enable(true); }
        else Serial.println("[dmrnet] usage: N [host port id password]");
      }
    }

    else if (ch == 'T') {
      String a = Serial.readStringUntil('\n'); int x = 0, y = 0, ms = 150;
      if (sscanf(a.c_str(), "%d %d %d", &x, &y, &ms) >= 2) { ms = constrain(ms, 50, 5000); displayInjectTap(x, y, ms); Serial.printf("[ui] tap %d,%d for %d ms\n", x, y, ms); }
    }
    else if (ch == 'P') {
      String a = Serial.readStringUntil('\n'); int p = a.toInt();
      displayLock(); ui::showPage(constrain(p, 0, 4)); displayUnlock();
    }
    else if (ch == 'h') {
      const mmdvm::Info& hi = mmdvm::info();
      Serial.printf("[heard] %u entries, hdr=%lu voice=%lu eot=%lu lost=%lu\n", hi.heardCount, (unsigned long)hi.dstarHdr,
                    (unsigned long)hi.dstarData, (unsigned long)hi.dstarEot, (unsigned long)hi.dstarLost);
      for (int i = 0; i < hi.heardCount; i++) {
        const mmdvm::Heard& e = hi.heard[i];
        Serial.printf("[heard %d] %s %s %lus ago frames=%u via='%s' raw='%s'\n", i, e.src, e.my, (unsigned long)((millis() - e.ms) / 1000), e.frames, e.via, e.raw + 3);
      }
    }
    else if (ch == 'w') {
      Serial.printf("[wifi] state=%s connected=%d ssid='%s' ip=%s rssi=%d msg='%s'\n", wifimgr::stateName(), wifimgr::connected(),
                    wifimgr::ssid().c_str(), wifimgr::ip().toString().c_str(), wifimgr::rssi(), wifimgr::lastMessage());
      for (int i = 0; i < wifimgr::savedCount(); i++) Serial.printf("[wifi]   saved %d: %s\n", i, wifimgr::savedSsid(i));
    }
    else if (ch == 'n') { wifimgr::startScan(); printScan = true; }
    else if (ch == 'x') wifimgr::connectTo("NoSuchNet-test", "wrongpassword1");
  }

  // Talk to the modem: version until it answers, then configure once, then poll status every 250 ms (100 ms while feeding a
  // transmission); the modem falls back to idle if it hears no GET_STATUS for ~2 s.
  const mmdvm::Info& m = mmdvm::info();
  if ((int32_t)(now - lastPoll) >= 0) {
    if (!m.gotVersion) { mmdvm::requestVersion(); lastPoll = now + 1000; }
    else {
      if (m.cfg == mmdvm::CfgState::IDLE) mmdvm::startConfig();
      mmdvm::requestStatus(); lastPoll = now + (echo::busy() || dmrvoice::sendingToRadio() ? 100 : 250);
    }
  }

  ui::update(now);

  if (now - lastLog >= 5000) {
    lastLog = now;
    Serial.printf("[loop] longest gap between iterations in the last 5 s: %lu ms\n", (unsigned long)maxGap);
    maxGap = 0;
    Serial.printf("[link] status asked=%lu answered=%lu longest gap=%lu ms junk=%lu resync=%lu\n", (unsigned long)m.statusReqs, (unsigned long)m.statusReps,
                  (unsigned long)mmdvm::takeGapMax(), (unsigned long)m.junk, (unsigned long)m.resyncs);
    Serial.printf("[modem] cfg=%d modes=%02X state=%s dstar hdr=%lu voice=%lu | ysf=%lu | nak=%lu reconf=%lu | heap %u psram %u\n",
                  (int)m.cfg, mmdvm::statusModes(), mmdvm::stateName(mmdvm::statusState()), (unsigned long)m.dstarHdr,
                  (unsigned long)m.dstarData, (unsigned long)m.ysfData, (unsigned long)m.naks, (unsigned long)m.reconfigs,
                  (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getFreePsram());
  }
  delay(2);
}
