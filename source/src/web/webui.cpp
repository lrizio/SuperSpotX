#include "webui.h"
#include "../devname.h"
#include <WiFi.h>
#include <WebServer.h>
#include <WebSocketsServer.h>
#include <ESPmDNS.h>
#include <Update.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <time.h>
#include <esp_heap_caps.h>
#include "config.h"
#include "../app.h"
#include "../modem/mmdvm.h"
#include "../modem/boottest.h"
#include "../dstar/echo.h"
#include "../dstar/dextra.h"
#include "../ysf/ysf_net.h"
#include "../dv/dv_link.h"
#include "../hostdb.h"
#include "../common_refs.h"
#include "../dmr/dmr_net.h"
#include "../dmr/dmr_voice.h"
#include "../net/wifi_mgr.h"
#include "../net/health.h"
#include "../presets.h"
#include "../screen.h"
#include "../calllog.h"
#include "../profiles.h"
#include <esp_task_wdt.h>
#include <lwip/sockets.h>
#include "../ui/ui.h"
#include "../hw/display.h"
#include "webpage_gz.h"
#if __has_include("web_secrets.h")
#include "web_secrets.h"
#endif
#include "../logtee.h"            // LAST include: Serial is the logging tee from here on

namespace webui {

static WebServer server(80);
// The library's own send waits many seconds on a page that has stopped receiving (a sleeping phone or laptop), which once stalled the main
// loop until the watchdog restarted the unit. These two give the push code the socket itself, so it can send without that wait.
class PushServer : public WebSocketsServer {
 public:
  using WebSocketsServer::WebSocketsServer;
  int fdOf(uint8_t num) { return _clients[num].tcp ? _clients[num].tcp->fd() : -1; }
  void drop(uint8_t num) { if (_clients[num].tcp) _clients[num].tcp->stop(); clientIsConnected(num); }   // no goodbye frame: that would wait too
};
static PushServer ws(81);
static bool started = false, mdnsUp = false, ntpUp = false;
static const char* HOSTNAME = "superspotx";
static char wsToken[17] = "";
static bool wsAuthed[WEBSOCKETS_SERVER_CLIENT_MAX];
static uint32_t rebootAt = 0;
static String devHost, devDisp, devLabel;                      // device name (devname.h): shown name and network host name

// Login: the user name and password live in flash (namespace "web"). Until they are changed the login is admin / admin.
// Change them in the System tab, or go back to admin / admin with the serial command W.
static String wUser = "admin", wPass = "admin";
static bool secured() { return wPass.length() > 0; }
static void loadLogin() {
  Preferences p; p.begin("web", false);
  wUser = p.getString("user", "admin");
  wPass = p.getString("pass", "admin");
  p.end();
}

// One scratch buffer in PSRAM (internal RAM is scarce: the web server, Wi-Fi and the display all need it). The users run one after another.
static const size_t SCRATCH = 3200;
static char* scratch = nullptr;
static char* getScratch() {
  if (!scratch) { scratch = (char*)heap_caps_malloc(SCRATCH, MALLOC_CAP_SPIRAM); if (!scratch) scratch = (char*)malloc(SCRATCH); }
  return scratch;
}

// ── helpers ──
static String esc(const char* s) {                                   // JSON string body: printable ASCII only (a bad byte must never break the JSON)
  String o;
  for (; s && *s; s++) {
    const unsigned char c = (unsigned char)*s;
    if (c == '"') o += "\\\"";
    else if (c == '\\') o += "\\\\";
    else if (c >= 0x20 && c < 0x7F) o += (char)c;
    else o += '?';
  }
  return o;
}
static String escLog(const char* s, size_t n) {                      // like esc() but keeps line breaks
  String o; o.reserve(n + 64);
  for (size_t i = 0; i < n; i++) {
    const unsigned char c = (unsigned char)s[i];
    if (c == '"') o += "\\\"";
    else if (c == '\\') o += "\\\\";
    else if (c == '\n') o += "\\n";
    else if (c >= 0x20 && c < 0x7F) o += (char)c;
    else o += '?';
  }
  return o;
}
static void kv(String& o, const char* k, const char* v, bool first = false) { if (!first) o += ","; o += "\""; o += k; o += "\":\""; o += esc(v); o += "\""; }
static void kn(String& o, const char* k, long v, bool first = false) { if (!first) o += ","; o += "\""; o += k; o += "\":"; o += String(v); }
static void kb(String& o, const char* k, bool v, bool first = false) { if (!first) o += ","; o += "\""; o += k; o += "\":"; o += v ? "true" : "false"; }

static bool fromAp() { return wifimgr::apActive() && server.client().localIP() == WiFi.softAPIP(); }
static bool credOk() { return secured() && server.authenticate(wUser.c_str(), wPass.c_str()); }
static bool authorised() {
  if (!secured() || fromAp()) return true;                       // a phone on the unit's own setup network already knows that network's key
  if (!credOk()) { server.requestAuthentication(BASIC_AUTH, "SuperSpot"); return false; }
  return true;
}
static void sendJson(const String& s, int code = 200) { server.sendHeader("Cache-Control", "no-store"); server.send(code, "application/json", s); }
static void ok(const char* msg = "") { String o = "{\"ok\":true,\"msg\":\""; o += esc(msg); o += "\"}"; sendJson(o); }
static void bad(const char* msg, int code = 400) { String o = "{\"ok\":false,\"msg\":\""; o += esc(msg); o += "\"}"; sendJson(o, code); }
// Operations that can change the firmware or the saved settings need a web password: without one the whole network could do it.
static bool strictAuth() {
  if (!secured()) { bad("Set a web login first (System tab, Login): this action is disabled while the web UI is open to everyone.", 403); return false; }
  if (!credOk()) { server.requestAuthentication(BASIC_AUTH, "SuperSpot"); return false; }   // firmware / restore / login: the real login, never the setup network
  return true;
}

static int modeNow() { const int m = appModeSel(); return m < 1 ? 1 : m; }
static const char* modeNameOf(int m) { static const char* n[] = { "D-STAR", "D-STAR", "YSF", "DMR", "P25", "NXDN", "M17" }; return n[m >= 0 && m <= 6 ? m : 0]; }
static const char* heardModeName(uint8_t m) {
  return m == mmdvm::MODE_DMR ? "DMR" : m == mmdvm::MODE_YSF ? "YSF" : m == mmdvm::MODE_P25 ? "P25" : m == mmdvm::MODE_NXDN ? "NXDN" : m == mmdvm::MODE_M17 ? "M17" : "D-STAR";
}
static long epoch() { time_t t = time(nullptr); return t > 1700000000 ? (long)t : 0; }

static String stateJson() {
  const mmdvm::Info& m = mmdvm::info();
  const mmdvm::RfConfig& c = mmdvm::config();
  const uint32_t now = millis();
  String o; o.reserve(4300);
  o += "{";
  kv(o, "fw", FW_VERSION, true); kn(o, "uptime", now / 1000); kn(o, "heap", ESP.getFreeHeap()); kn(o, "boots", appBootCount()); kv(o, "reset", appResetReason());
  kv(o, "host", devHost.c_str()); kv(o, "name", devDisp.c_str()); kv(o, "label", devLabel.c_str()); kn(o, "dmr_id", (long)dmrnet::id()); kn(o, "essid", devname::essid()); kv(o, "call", devname::ownCall()); kb(o, "call_set", devname::callSet()); kv(o, "loc", devname::station().loc); kv(o, "place", devname::station().place); kv(o, "country", devname::station().country); { char q[24]; snprintf(q, sizeof q, "%.5f", devname::station().lat); kv(o, "lat", q); snprintf(q, sizeof q, "%.5f", devname::station().lon); kv(o, "lon", q); } kn(o, "time", epoch()); kb(o, "secured", secured()); kv(o, "web_user", wUser.c_str()); kb(o, "btn_dark", appButtonTextDark());
  o += ",\"ap\":{"; kb(o, "on", wifimgr::apActive(), true); kv(o, "ssid", wifimgr::apActive() ? wifimgr::apSsid() : ""); kv(o, "pass", wifimgr::apActive() ? wifimgr::apPass() : ""); kn(o, "clients", wifimgr::apClients()); o += "}";
  o += ",\"wifi\":{"; kb(o, "ok", wifimgr::connected(), true); kv(o, "ssid", wifimgr::ssid().c_str()); kn(o, "rssi", wifimgr::rssi()); kv(o, "ip", wifimgr::ip().toString().c_str()); kv(o, "msg", wifimgr::lastMessage()); o += "}";
  o += ",\"net\":{"; kv(o, "internet", health::internetName(), true); kn(o, "quality", health::quality());
  kn(o, "gw_rtt", health::gateway().rttMs); kn(o, "gw_loss", health::gateway().lossPct); kn(o, "in_rtt", health::anchor().rttMs); kn(o, "in_loss", health::anchor().lossPct);
  kv(o, "host", health::hostName()); kn(o, "host_rtt", health::host().rttMs); kn(o, "host_loss", health::host().lossPct); o += "}";
  o += ",\"presets\":["; for (int i = 0; i < presets::count(); i++) { if (i) o += ","; o += "{"; kv(o, "name", presets::get(i).name, true); kn(o, "hz", (long)presets::get(i).hz); kn(o, "pwr", presets::get(i).pwr); o += "}"; } o += "]";
  o += ",\"profiles\":["; for (int i = 0; i < profiles::count(); i++) { const profiles::Profile& p = profiles::get(i); if (i) o += ","; o += "{"; kv(o, "name", p.name, true); kn(o, "mode", p.mode); kn(o, "hz", (long)p.hz); kn(o, "pwr", p.pwr); kv(o, "link", p.link); kv(o, "ssid", p.ssid); o += "}"; } o += "]";
  o += ",\"screen\":{"; kn(o, "day", screen::day(), true); kn(o, "dim", screen::dim()); kn(o, "night", screen::night()); kn(o, "idle", screen::idleS()); kb(o, "night_on", screen::nightOn()); kb(o, "alert", screen::alertOn()); o += "}";
  kn(o, "mode", modeNow()); kv(o, "mode_name", modeNameOf(modeNow()));
  o += ",\"modem\":{"; kb(o, "alive", m.gotStatus && now - m.statusMs < 4000, true); kv(o, "state", m.gotStatus ? mmdvm::stateName(mmdvm::statusState()) : "-");
  kb(o, "configured", m.cfg == mmdvm::CfgState::DONE); kv(o, "desc", m.desc);
  kn(o, "rx_hz", (long)(c.rxHz + c.rxOffsetHz)); kn(o, "tx_hz", (long)(c.txHz + c.txOffsetHz)); kn(o, "offset", c.rxOffsetHz); kv(o, "offset_for", modeNow() == 2 ? "YSF" : "all modes except YSF");
  kn(o, "freq_hz", (long)c.rxHz); kv(o, "freq_msg", appFreqMessage()); kn(o, "power", c.powerPct); kn(o, "naks", m.naks);
  kn(o, "dstar_hdr", m.dstarHdr); kn(o, "dstar_voice", m.dstarData); kn(o, "dstar_lost", m.dstarLost); kn(o, "dstar_noise", m.dstarNoise); kn(o, "ysf_frames", m.ysfData); kn(o, "ysf_lost", m.ysfLost);
  kn(o, "dmr_frames", m.dmrData); kn(o, "dmr_lost", m.dmrLost); kn(o, "p25_frames", m.p25Data); kn(o, "nxdn_frames", m.nxdnData); kn(o, "m17_frames", m.m17Data); kb(o, "m17_ok", !m.gotVersion || mmdvm::modeSupported(6)); kn(o, "activity_age", m.activityMs ? (long)(now - m.activityMs) / 1000 : -1);
  o += "}";
  o += ",\"tx\":{"; kb(o, "armed", echo::armed(), true); kn(o, "armed_s", echo::armRemainingS()); kb(o, "echo_busy", echo::busy()); o += "}";
  o += ",\"rssi\":"; o += String(m.rssiRaw && m.rssiMs && now - m.rssiMs < 4000 ? mmdvm::rssiDbm(m.rssiRaw) : 0);
  o += ",\"heard\":[";
  for (int i = 0; i < m.heardCount; i++) {
    const mmdvm::Heard& h = m.heard[i];
    if (i) o += ",";
    o += "{"; kv(o, "mode", heardModeName(h.mode), true); kv(o, "src", h.src); kv(o, "call", h.my); kv(o, "sfx", h.sfx); kv(o, "to", h.ur); kv(o, "via", h.isRf() ? h.rpt1 : h.via);
    kn(o, "frames", h.frames); kn(o, "age", (long)(now - h.ms) / 1000); kn(o, "rssi", h.rssi ? mmdvm::rssiDbm(h.rssi) : 0); o += "}";
  }
  o += "]";
  o += ",\"common\":["; { int n = 0; const refs::Common* cl = refs::list(modeNow(), n); for (int i = 0; i < n; i++) { if (i) o += ","; o += "{"; kv(o, "code", cl[i].code, true); kv(o, "label", cl[i].label); o += "}"; } } o += "]";
  // D-STAR reflector
  o += ",\"dstar\":{"; kb(o, "wanted", dextra::wanted(), true); kb(o, "linked", dextra::linked()); kv(o, "target", dextra::target()); kv(o, "name", dextra::name());
  char md[2] = { dextra::module(), 0 }; kv(o, "module", dextra::module() ? md : ""); kv(o, "proto", dextra::protoPrefix()); kv(o, "msg", dextra::message()); kv(o, "tx_note", dextra::lastTxNote());
  o += ",\"recent\":["; for (int i = 0; i < dextra::recentCount(); i++) { if (i) o += ","; o += "\""; o += esc(dextra::recent(i)); o += "\""; } o += "]";
  const dextra::RefCall& dc = dextra::lastCall(); kv(o, "call", dc.my); kv(o, "call_sfx", dc.sfx); kn(o, "call_age", dc.lastMs ? (long)(now - dc.lastMs) / 1000 : -1);
  o += "}";
  // YSF / FCS reflector
  o += ",\"ysf\":{"; kb(o, "wanted", ysfnet::wanted(), true); kb(o, "linked", ysfnet::linked()); kv(o, "target", ysfnet::target()); kv(o, "proto", ysfnet::protoName());
  kv(o, "room", ysfnet::roomLabel()); kv(o, "msg", ysfnet::message()); kv(o, "tx_note", ysfnet::lastTxNote());
  o += ",\"recent\":["; for (int i = 0; i < ysfnet::recentCount(); i++) { if (i) o += ","; o += "{"; kv(o, "code", ysfnet::recentCode(i), true); kv(o, "label", ysfnet::recentLabel(i)); o += "}"; } o += "]";
  const ysfnet::NetCall& yc = ysfnet::lastCall(); kv(o, "call", yc.src); kn(o, "call_age", yc.lastMs ? (long)(now - yc.lastMs) / 1000 : -1);
  o += "}";
  // P25 / NXDN / M17 reflector of the mode in use
  if (dv::Link* l = dv::active()) {
    o += ",\"dv\":{"; kb(o, "wanted", l->wanted(), true); kb(o, "linked", l->linked()); kv(o, "name", l->name()); kv(o, "target", l->target()); kv(o, "msg", l->message()); kv(o, "tx_note", l->lastTxNote());
    o += ",\"recent\":["; for (int i = 0; i < l->recentCount(); i++) { if (i) o += ","; o += "{"; kv(o, "code", l->recentCode(i), true); kv(o, "label", l->recentLabel(i)); o += "}"; } o += "]";
    const dv::NetCall& vc = l->lastCall(); kv(o, "call", vc.src); kn(o, "call_age", vc.lastMs ? (long)(now - vc.lastMs) / 1000 : -1);
    o += "}";
  }
  // DMR network
  o += ",\"dmr\":{"; kb(o, "enabled", dmrnet::enabled(), true); kb(o, "connected", dmrnet::connected()); kv(o, "state", dmrnet::stateName()); kv(o, "msg", dmrnet::message()); kv(o, "net", dmrnet::targetName());
  kn(o, "tg", dmrnet::talkgroup()); kv(o, "options", dmrnet::options()); kv(o, "tx_note", dmrvoice::lastTxNote());
  kv(o, "host", dmrnet::host()); kn(o, "port", dmrnet::port()); kv(o, "net_name", dmrnet::targetName()); kv(o, "def_options", dmrnet::defaultOptions()); kb(o, "has_pass", dmrnet::hasPassword()); kn(o, "src", dmrnet::source());
  o += ",\"recent\":["; for (int i = 0; i < dmrnet::recentCount(); i++) { if (i) o += ","; o += String((unsigned long)dmrnet::recentTg(i)); } o += "]";
  const dmrnet::NetCall& nc = dmrnet::lastCall(); kn(o, "call_src", nc.src); kn(o, "call_tg", nc.dst); kn(o, "call_slot", nc.slot); kn(o, "call_age", nc.lastMs ? (long)(now - nc.lastMs) / 1000 : -1);
  o += "}}";
  return o;
}

// ShackDash / hotspot-display compatible status (same keys as the WPSD /m5status.php)
static String m5Json() {
  const mmdvm::Info& m = mmdvm::info();
  const mmdvm::RfConfig& c = mmdvm::config();
  const uint32_t now = millis();
  const long ep = epoch();
  String o; o.reserve(1200);
  o += "{"; kn(o, "time", ep, true); kv(o, "hostname", devHost.c_str()); kv(o, "name", devDisp.c_str()); kn(o, "cpu_temp", (long)temperatureRead()); kn(o, "uptime", now / 1000); kn(o, "load", 0);
  kb(o, "mmdvm_running", m.gotStatus && now - m.statusMs < 4000);
  char f[16]; snprintf(f, sizeof f, "%.4f", c.rxHz / 1e6); o += ",\"rx_freq\":"; o += f;
  snprintf(f, sizeof f, "%.4f", c.txHz / 1e6); o += ",\"tx_freq\":"; o += f;
  bool lk = false; String target;
  if (c.dmr) { lk = dmrnet::connected(); if (lk) target = dmrnet::talkgroup() ? "TG " + String((unsigned long)dmrnet::talkgroup()) + " " + dmrnet::targetName() : String(dmrnet::targetName()); }                       // only the link of the mode in use counts
  else if (c.ysf && !c.dstar) { lk = ysfnet::linked(); if (lk) target = ysfnet::target(); }
  else if (dv::Link* l = dv::active()) { lk = l->linked(); if (lk) target = String(l->name()) + " " + l->target(); }
  else if (dextra::linked()) { lk = true; target = dextra::target(); }
  o += ",\"link\":{"; kv(o, "state", lk ? "linked" : "unlinked", true); kv(o, "target", target.c_str()); kn(o, "since", 0); o += "}";
  kv(o, "label", devLabel.length() ? devLabel.c_str() : target.c_str()); kv(o, "label_set", devLabel.c_str());
  o += ",\"lastheard\":[";
  for (int i = 0; i < m.heardCount && i < 6; i++) {
    const mmdvm::Heard& h = m.heard[i]; if (i) o += ",";
    o += "{"; kv(o, "call", h.my, true); kv(o, "sfx", h.sfx); kv(o, "src", h.isRf() ? "RF" : "NET"); kv(o, "to", h.ur); kn(o, "time", ep ? ep - (long)(now - h.ms) / 1000 : 0); kn(o, "dur", h.frames / 50); kn(o, "ber", 0); kn(o, "loss", 0); o += "}";
  }
  o += "]";
  o += ",\"tx_active\":null"; o += ","; kv(o, "fw", "SuperSpot " FW_VERSION, true); kv(o, "device", "superspotx"); kv(o, "modem", m.desc);
  o += "}";
  return o;
}


// ── /status: a small hotspot status page with the memory figures. Plain HTML written straight to the socket in short pieces (no big String,
//    no JavaScript, no WebSocket), refreshed by the browser every 10 s; /status.txt is the same as key=value lines for scripts. ──
static void putHtml(const char* s) {                                         // HTML-escaped text
  char b[96]; size_t o = 0;
  for (; *s; s++) {
    const char* r = *s == '<' ? "&lt;" : *s == '>' ? "&gt;" : *s == '&' ? "&amp;" : nullptr;
    const size_t n = r ? strlen(r) : 1;
    if (o + n >= sizeof b) { b[o] = 0; server.sendContent(b); o = 0; }
    if (r) { memcpy(b + o, r, n); o += n; } else b[o++] = *s;
  }
  if (o) { b[o] = 0; server.sendContent(b); }
}
static void sp(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void sp(const char* fmt, ...) {
  char b[256]; va_list a; va_start(a, fmt); vsnprintf(b, sizeof b, fmt, a); va_end(a); server.sendContent(b);
}
static void row(const char* k, const char* v) { server.sendContent("<tr><td>"); server.sendContent(k); server.sendContent("</td><td>"); putHtml(v); server.sendContent("</td></tr>"); }
static const char* linkText(char* b, size_t n) {
  if (dextra::linked()) snprintf(b, n, "D-STAR %s", dextra::target());
  else if (ysfnet::linked()) snprintf(b, n, "YSF %s", ysfnet::target());
  else if (dv::active() && dv::active()->linked()) snprintf(b, n, "%s %s", dv::active()->name(), dv::active()->target());
  else if (dmrnet::connected()) snprintf(b, n, "DMR %s", dmrnet::targetName());
  else snprintf(b, n, "not linked");
  return b;
}
static void handleStatus() {
  if (!authorised()) return;
  const bool txt = server.uri() == "/status.txt";
  const mmdvm::Info& m = mmdvm::info(); const mmdvm::RfConfig& c = mmdvm::config();
  const uint32_t now = millis(), up = now / 1000;
  const bool alive = m.gotStatus && now - m.statusMs < 4000;
  char lk[80]; linkText(lk, sizeof lk);
  server.sendHeader("Cache-Control", "no-store");
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  if (txt) {
    server.send(200, "text/plain", "");
    sp("firmware=SuperSpotX %s\nuptime_s=%lu\nmode=%s\nfrequency_mhz=%.4f\npower_pct=%d\nmodem=%s\nmodem_state=%s\n", FW_VERSION, (unsigned long)up,
       modeNameOf(modeNow()), c.rxHz / 1e6, c.powerPct, alive ? "answering" : "silent", m.gotStatus ? mmdvm::stateName(mmdvm::statusState()) : "-");
    sp("tx=%s\nlink=%s\nwifi_ssid=%s\nwifi_rssi_dbm=%d\nip=%s\ninternet=%s\n", echo::armed() ? "armed" : (dextra::linked() || ysfnet::linked() || (dv::active() && dv::active()->linked()) || (mmdvm::config().dmr && dmrnet::connected())) ? "live (linked)" : "rx only",
       lk, wifimgr::ssid().c_str(), wifimgr::rssi(), wifimgr::ip().toString().c_str(), health::internetName());
    sp("heap_free=%u\nheap_min_free=%u\nheap_largest_block=%u\nheap_total=%u\npsram_free=%u\npsram_total=%u\nboots=%lu\nreset_reason=%s\n",
       (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMinFreeHeap(), (unsigned)ESP.getMaxAllocHeap(), (unsigned)ESP.getHeapSize(),
       (unsigned)ESP.getFreePsram(), (unsigned)ESP.getPsramSize(), (unsigned long)appBootCount(), appResetReason());
    server.sendContent("");
    return;
  }
  server.send(200, "text/html", "");
  server.sendContent("<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'><meta http-equiv=refresh content=10>"
     "<title>SuperSpotX status</title><style>body{font:15px system-ui,sans-serif;background:#0b1220;color:#e8eef9;margin:12px}"
     "h1{font-size:19px;margin:0 0 8px}h2{font-size:13px;color:#7fb2ff;margin:14px 0 4px;text-transform:uppercase;letter-spacing:.05em}"
     "table{border-collapse:collapse;width:100%;max-width:560px}td{padding:3px 8px;border-bottom:1px solid #1d2a44}td:first-child{color:#9fb0cc;width:42%}"
     ".g{color:#5fe39a}.r{color:#ff7a6b}a{color:#7fb2ff}</style>");
  sp("<h1>SuperSpotX <small style='color:#9fb0cc'>v%s</small></h1>", FW_VERSION);
  server.sendContent("<h2>Hotspot</h2><table>");
  row("Mode", modeNameOf(modeNow()));
  char b[96];
  snprintf(b, sizeof b, "%.4f MHz simplex, power %d %%", (c.rxHz + c.rxOffsetHz) / 1e6, c.powerPct); row("Frequency", b);
  snprintf(b, sizeof b, "%s, %s%s", alive ? "answering" : "SILENT", m.gotStatus ? mmdvm::stateName(mmdvm::statusState()) : "-", m.cfg == mmdvm::CfgState::DONE ? ", configured" : ", not configured"); row("Modem", b);
  row("Transmit", echo::armed() ? "echo test armed" : (dextra::linked() || ysfnet::linked() || (dv::active() && dv::active()->linked()) || (mmdvm::config().dmr && dmrnet::connected())) ? "live while linked" : "receive only");
  row("Link", lk);
  snprintf(b, sizeof b, "D-STAR hdr %lu voice %lu lost %lu noise %lu", (unsigned long)m.dstarHdr, (unsigned long)m.dstarData, (unsigned long)m.dstarLost, (unsigned long)m.dstarNoise); row("Frames", b);
  server.sendContent("</table><h2>Network</h2><table>");
  snprintf(b, sizeof b, "%s %d dBm, %s", wifimgr::ssid().c_str(), wifimgr::rssi(), wifimgr::ip().toString().c_str()); row("Wi-Fi", b);
  snprintf(b, sizeof b, "%s, router %d ms, internet %d ms", health::internetName(), (int)health::gateway().rttMs, (int)health::anchor().rttMs); row("Connection", b);
  server.sendContent("</table><h2>Memory</h2><table>");
  snprintf(b, sizeof b, "%u of %u bytes (lowest since boot %u)", (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getHeapSize(), (unsigned)ESP.getMinFreeHeap()); row("Internal RAM free", b);
  snprintf(b, sizeof b, "%u bytes", (unsigned)ESP.getMaxAllocHeap()); row("Largest free block", b);
  snprintf(b, sizeof b, "%u of %u bytes", (unsigned)ESP.getFreePsram(), (unsigned)ESP.getPsramSize()); row("PSRAM free", b);
  server.sendContent("</table><h2>System</h2><table>");
  snprintf(b, sizeof b, "%lud %02lu:%02lu:%02lu", (unsigned long)(up / 86400), (unsigned long)(up / 3600 % 24), (unsigned long)(up / 60 % 60), (unsigned long)(up % 60)); row("Uptime", b);
  snprintf(b, sizeof b, "boot #%lu, last restart: %s", (unsigned long)appBootCount(), appResetReason()); row("Restarts", b);
  snprintf(b, sizeof b, "%d C", (int)temperatureRead()); row("Chip temperature", b);
  server.sendContent("</table><h2>Last heard</h2><table>");
  if (!m.heardCount) row("-", "nothing heard yet");
  for (int i = 0; i < m.heardCount && i < 6; i++) {
    const mmdvm::Heard& h = m.heard[i];
    snprintf(b, sizeof b, "%s %s%s%s", h.isRf() ? "RF" : "NET", h.my, h.sfx[0] ? "/" : "", h.sfx);
    char age[24]; snprintf(age, sizeof age, "%lu s ago", (unsigned long)((now - h.ms) / 1000)); row(age, b);
  }
  server.sendContent("</table><p style='color:#9fb0cc;font-size:12px'>Refreshes every 10 s. <a href=/>Full control page</a> &middot; <a href=/status.txt>plain text</a></p>");
  server.sendContent("");
}

// ── commands ──
// Reset to Defaults: erase the saved settings so that each part starts with its built-in default after a restart.
// KEPT: Wi-Fi networks and setup-network password ("wifi"), web login ("web"), device name, station details, DMR ID and ESSID ("devname"), DMR network login ("dmrcfg"), the boot
// counter, the call history and the DMR ID list. A new saved setting must be added here (or deliberately left to be kept).
static bool resetToDefaults() {
  dextra::unlink(); ysfnet::unlink(); dv::unlinkAll(); dmrnet::enable(false);      // say goodbye to a linked reflector first
  Preferences p; bool good = true;
  static const char* const WHOLE[] = { "screen", "presets", "profiles", "dextra", "ysfnet", "dmr", "uilock" };
  for (const char* ns : WHOLE) { if (p.begin(ns, false)) { good = p.clear() && good; p.end(); } else good = false; }
  for (int s = dv::SEL_P25; s <= dv::SEL_M17; s++) { char ns[8]; snprintf(ns, sizeof ns, "dv%d", s); if (p.begin(ns, false)) { good = p.clear() && good; p.end(); } else good = false; }
  static const char* const RADIO[] = { "mode", "freq", "pwr", "rxoff", "rxoffo", "rxoffn", "rxoffd", "rxoffp", "rxoffm", "btndark" };      // "boots" stays
  if (p.begin("hotspot", false)) { for (const char* k : RADIO) if (p.isKey(k)) good = p.remove(k) && good; p.end(); } else good = false;
  return good;
}

static void handleCmd() {
  if (!authorised()) return;
  const String c = server.arg("c"), v = server.arg("v");
  if (c == "mode") { const int m = v.toInt(); if (m < 1 || m > 6) return bad("mode must be 1 to 6"); appSetMode(m); return ok("mode changed"); }
  if (c == "arm") { echo::arm(v == "toggle" ? !echo::armed() : v == "on"); return ok(echo::armed() ? "armed" : "disarmed"); }
  if (c == "clear") { mmdvm::clearCounters(); return ok("counters cleared"); }
  if (c == "dstar_link") {
    String name = server.arg("name"), mod = server.arg("module");
    if (!dextra::selectText((name.indexOf('.') >= 0 ? name + " " + mod : name + mod).c_str())) return bad(dextra::message());
    if (modeNow() != 1) appSetMode(1);
    dextra::link(dextra::name(), dextra::module()); return ok(dextra::message());
  }
  if (c == "dstar_unlink") { dextra::unlink(); return ok("unlinked"); }
  if (c == "dstar_proto") { for (int i = 0; i < 3 && v != String(dextra::protoPrefix()); i++) dextra::cycleProto(); return ok(dextra::protoPrefix()); }
  if (c == "ysf_link") {
    const bool fcs = server.arg("proto") == "fcs"; ysfnet::setProto(fcs);
    String text = server.arg("name"); if (fcs && text.indexOf('.') < 0 && server.arg("room").length()) { while (text.length() < 3) text = "0" + text; text += server.arg("room"); }
    if (!ysfnet::selectText(text.c_str())) return bad(ysfnet::message());
    if (modeNow() != 2) appSetMode(2);
    if (!ysfnet::link()) return bad(ysfnet::message());
    return ok(ysfnet::message());
  }
  if (c == "ysf_unlink") { ysfnet::unlink(); return ok("unlinked"); }
  if (c == "dv_link") {
    dv::Link* l = dv::active(); if (!l) return bad("switch to P25, NXDN or M17 first");
    if (v.length() && !l->selectText(v.c_str())) return bad(l->message());
    if (!l->link()) return bad(l->message());
    return ok(l->message());
  }
  if (c == "dv_unlink") { if (dv::Link* l = dv::active()) l->unlink(); return ok("unlinked"); }
  if (c == "dmr_tg") {
    char* e = nullptr; const unsigned long tg = strtoul(v.c_str(), &e, 10);
    if (!v.length() || *e || tg > 16777215UL) return bad("talkgroup must be a number from 1 to 16777215 (0 = default list)");
    dmrnet::setTalkgroup(tg); return ok(tg ? "talkgroup selected" : "default talkgroups selected");
  }
  if (c == "dmr_net") { if (v == "on" && modeNow() != 3) appSetMode(3); dmrnet::enable(v == "on"); return ok(dmrnet::message()); }
  if (c == "freq") { if (!appSetFrequencyMHz(v.toDouble())) return bad(appFreqMessage()); return ok(appFreqMessage()); }
  if (c == "page") { displayLock(); ui::showPage(constrain(v.toInt(), 0, 4)); displayUnlock(); return ok("page shown"); }
  if (c == "tap") { displayInjectTap(server.arg("x").toInt(), server.arg("y").toInt()); return ok("tap sent"); }
  if (c == "heard_link") {
    if (!appLinkVia(server.arg("m").toInt(), v.c_str())) return bad("could not link that reflector");
    return ok("linking the reflector");
  }
  if (c == "factory_reset") {
    if (!strictAuth()) return;
    if (v != "yes") return bad("not reset: the confirmation is missing");
    Serial.println("[web] reset to defaults");
    const bool good = resetToDefaults();
    rebootAt = millis() + 1200;
    if (!good) return bad("some settings could not be reset (see the log); restarting", 500);
    return ok("settings reset to defaults, restarting");
  }
  if (c == "calllog_clear") { if (!strictAuth()) return; calllog::clear(); return ok("call history cleared"); }
  if (c == "profile_save") {
    if (!appCaptureProfile(server.arg("name").c_str(), server.arg("bind") == "1")) return bad("not saved: give it a name (letters, digits, space) and at most 8 profiles");
    return ok("profile saved from the current set-up");
  }
  if (c == "profile_use") { if (!appApplyProfile(v.toInt())) return bad("no such profile"); return ok("profile applied"); }
  if (c == "profile_del") { if (!profiles::remove(v.toInt())) return bad("no such profile"); return ok("profile deleted"); }
  if (c == "profile_bind") {
    const int i = v.toInt(); if (i < 0 || i >= profiles::count()) return bad("no such profile");
    if (profiles::get(i).ssid[0]) { profiles::bind(i, ""); return ok("profile no longer applied automatically"); }
    if (!wifimgr::connected()) return bad("connect to the network first");
    profiles::bind(i, wifimgr::ssid().c_str()); return ok("profile will be applied when this network is joined");
  }
  if (c == "screen") {
    if (server.hasArg("day")) screen::setDay(server.arg("day").toInt());
    if (server.hasArg("dim")) screen::setDim(server.arg("dim").toInt());
    if (server.hasArg("night")) screen::setNight(server.arg("night").toInt());
    if (server.hasArg("idle")) screen::setIdleS(server.arg("idle").toInt());
    if (server.hasArg("night_on")) screen::setNightOn(server.arg("night_on") == "1");
    if (server.hasArg("alert")) screen::setAlertOn(server.arg("alert") == "1");
    return ok("screen settings saved");
  }
  if (c == "wdt_test") {                                              // test of the watchdog: hang the main loop on purpose
    if (!strictAuth()) return;
    ok("hanging the main loop on purpose: the watchdog should restart the unit in about 30 seconds");
    server.client().flush();
    for (;;) delay(1000);
  }
  if (c == "power") { const int pc = v.toInt(); if (pc < 1 || pc > 100) return bad("power must be 1 to 100 percent"); appSetPowerPct(pc); return ok("power set"); }
  if (c == "preset_save") {
    const double mhz = server.hasArg("mhz") && server.arg("mhz").length() ? server.arg("mhz").toDouble() : appFrequencyHz() / 1e6;
    const int pc = server.hasArg("pwr") && server.arg("pwr").length() ? server.arg("pwr").toInt() : appPowerPct();
    if (!presets::save(server.arg("name").c_str(), (uint32_t)(mhz * 1e6 + 0.5), (uint8_t)pc)) return bad("not saved: give it a name (letters, digits, space), 100-999 MHz, power 1-100, and at most 8 presets");
    return ok("preset saved");
  }
  if (c == "preset_apply") { if (!appApplyPreset(v.toInt())) return bad("no such preset"); return ok("preset in use"); }
  if (c == "preset_del") { if (!presets::remove(v.toInt())) return bad("cannot delete that (at least one preset stays)"); return ok("preset deleted"); }
  if (c == "hosts_update") { if (!hostdb::startUpdate()) return bad("an update is already running, or there is no Wi-Fi"); return ok("downloading the reflector lists"); }
  if (c == "health_check") { health::checkNow(); return ok("checking"); }
  if (c == "ap_newpass") { if (!strictAuth()) return; wifimgr::apNewPass(); return ok("new setup password made"); }
  if (c == "ap") { wifimgr::apSet(v == "on"); return ok(v == "on" ? "setup network on" : "setup network off"); }
  if (c == "btntext") { ok("restarting with the new button text"); appSetButtonText(v == "dark"); return; }
  if (c == "offset") { appSetOffset(v.toInt()); return ok("offset saved"); }
  if (c == "wifi_scan") { wifimgr::startScan(); return ok("scanning"); }
  if (c == "wifi_connect") { wifimgr::connectTo(server.arg("ssid").c_str(), server.hasArg("pass") ? server.arg("pass").c_str() : nullptr); return ok("connecting"); }
  if (c == "wifi_forget") { wifimgr::forget(server.arg("ssid").c_str()); return ok("forgotten"); }
  if (c == "reboot") { ok("rebooting"); rebootAt = millis() + 600; return; }
  bad("unknown command");
}

static void handleWifi() {
  if (!authorised()) return;
  String o = "{"; kb(o, "scanning", wifimgr::scanning(), true); o += ",\"list\":[";
  for (int i = 0; i < wifimgr::scanCount(); i++) { const wifimgr::ScanItem& it = wifimgr::scanItem(i); if (i) o += ","; o += "{"; kv(o, "ssid", it.ssid, true); kn(o, "rssi", it.rssi); kb(o, "open", it.open); kb(o, "saved", it.saved); o += "}"; }
  o += "],\"saved\":["; for (int i = 0; i < wifimgr::savedCount(); i++) { if (i) o += ","; o += "\""; o += esc(wifimgr::savedSsid(i)); o += "\""; }
  o += "]}"; sendJson(o);
}

static void handleHosts() {
  if (!authorised()) return;
  const String type = server.arg("type"), q = server.arg("q");
  const int dvSel = type == "p25" ? dv::SEL_P25 : type == "nxdn" ? dv::SEL_NXDN : type == "m17" ? dv::SEL_M17 : 0;
  if (dvSel) { sendJson(dv::forSel(dvSel)->searchJson(q.c_str(), 40)); return; }
  sendJson(type == "ysf" ? ysfnet::searchJson(q.c_str(), 40) : dextra::searchJson(type.c_str(), q.c_str(), 40));
}

// ── screenshot of the touch screen as a 24-bit BMP (rotated to the way the screen is read), streamed row by row ──
static void handleScreen() {
  if (!authorised()) return;
  uint16_t* fb = displayGrabFrame();
  if (!fb) return bad("no memory for a screenshot", 500);
  const int w = LCD_W, h = LCD_H, rowBytes = w * 3;                   // 480 * 3 = 1440, already a multiple of 4
  const uint32_t dataSize = (uint32_t)rowBytes * h, fileSize = 54 + dataSize;
  uint8_t hdr[54] = {0};
  hdr[0] = 'B'; hdr[1] = 'M'; memcpy(hdr + 2, &fileSize, 4); hdr[10] = 54; hdr[14] = 40;
  memcpy(hdr + 18, &w, 4); memcpy(hdr + 22, &h, 4); hdr[26] = 1; hdr[28] = 24; memcpy(hdr + 34, &dataSize, 4);
  server.sendHeader("Cache-Control", "no-store");
  server.setContentLength(fileSize);
  server.send(200, "image/bmp", "");
  server.sendContent((const char*)hdr, 54);
  uint8_t* row = (uint8_t*)getScratch();
  for (int r = 0; r < h; r++) {                                         // BMP rows run bottom to top
#if DISPLAY_GRAB_ROTATED
    const uint16_t* src = fb + (size_t)r * w;                           // VIEWE panel is mounted rotated by 180 degrees
#else
    const uint16_t* src = fb + (size_t)(h - 1 - r) * w;
#endif
    for (int x = 0; x < w; x++) {
#if DISPLAY_GRAB_ROTATED
      const uint16_t c = src[w - 1 - x];
#else
      const uint16_t c = src[x];
#endif
      row[x * 3 + 0] = (c & 31) << 3; row[x * 3 + 1] = ((c >> 5) & 63) << 2; row[x * 3 + 2] = ((c >> 11) & 31) << 3;
    }
    server.sendContent((const char*)row, rowBytes);
  }
  free(fb);
}

// ── log viewer ──
static void handleLog() {
  if (!authorised()) return;
  if (server.arg("dl") == "1") {                                       // whole ring as a text file
    server.sendHeader("Content-Disposition", "attachment; filename=superspot-log.txt");
    server.setContentLength(CONTENT_LENGTH_UNKNOWN);
    server.send(200, "text/plain", "");
    char* chunk = getScratch(); uint32_t pos = 0, next = 0;
    for (;;) { size_t n = logtee::copySince(pos, chunk, 1500, &next); if (!n) break; server.sendContent(chunk, n); pos = next; }
    return;
  }
  char* buf = getScratch(); uint32_t next = 0;
  const size_t n = logtee::copySince(strtoul(server.arg("since").c_str(), nullptr, 10), buf, 3000, &next);
  String o = "{\"next\":"; o += String(next); o += ",\"text\":\""; o += escLog(buf, n); o += "\"}";
  sendJson(o);
}

// ── backup / restore of the saved settings (JSON file) ──
static void handleBackup() {
  if (!authorised()) return;
  const bool withWifi = server.arg("wifi") == "1";
  if (withWifi && !secured()) return bad("Wi-Fi passwords can only be included when a web password is set", 403);
  JsonDocument d;
  d["format"] = "SuperSpot settings backup"; d["fw"] = FW_VERSION;
  Preferences p;
  p.begin("hotspot", true);
  JsonObject h = d["hotspot"].to<JsonObject>();
  h["pwr"] = p.getUChar("pwr", RF_POWER_PCT); h["mode"] = p.getUChar("mode", 1); h["freq"] = p.getUInt("freq", RF_RX_HZ); h["rxoff"] = p.getInt("rxoff", -475); h["rxoffo"] = p.getInt("rxoffo", 0); h["rxoffn"] = p.getInt("rxoffn", 175); h["rxoffd"] = p.getInt("rxoffd", p.getInt("rxoffo", 0)); h["rxoffp"] = p.getInt("rxoffp", p.getInt("rxoffo", 0)); h["rxoffm"] = p.getInt("rxoffm", p.getInt("rxoffo", 0));
  p.end();
  { JsonObject sc = d["screen"].to<JsonObject>(); sc["day"] = screen::day(); sc["dim"] = screen::dim(); sc["night"] = screen::night(); sc["idle"] = screen::idleS(); sc["night_on"] = screen::nightOn(); sc["alert"] = screen::alertOn(); }
  { JsonArray pf = d["profiles"].to<JsonArray>(); for (int i = 0; i < profiles::count(); i++) { const profiles::Profile& p = profiles::get(i); JsonObject po = pf.add<JsonObject>(); po["name"] = p.name; po["mode"] = p.mode; po["hz"] = p.hz; po["pwr"] = p.pwr; po["link"] = p.link; po["ssid"] = p.ssid; } }
  { JsonArray pa = d["presets"].to<JsonArray>(); for (int i = 0; i < presets::count(); i++) { JsonObject po = pa.add<JsonObject>(); po["name"] = presets::get(i).name; po["hz"] = presets::get(i).hz; po["pwr"] = presets::get(i).pwr; } }
  p.begin("dextra", true);
  JsonObject x = d["dextra"].to<JsonObject>();
  x["name"] = p.getString("name", ""); x["mod"] = p.getString("mod", "D"); x["proto"] = p.getUChar("proto", 0); x["auto"] = p.getBool("auto", false); x["recent"] = p.getString("recent", "");
  p.end();
  p.begin("ysfnet", true);
  JsonObject y = d["ysfnet"].to<JsonObject>();
  y["fcs"] = p.getBool("fcs", false); y["id"] = p.getUInt("id", 0); y["num"] = p.getInt("num", 0); y["room"] = p.getInt("room", 1); y["auto"] = p.getBool("auto", false); y["recent"] = p.getString("recent", "");
  p.end();
  for (int s = dv::SEL_P25; s <= dv::SEL_M17; s++) {
    char ns[8]; snprintf(ns, sizeof ns, "dv%d", s);
    p.begin(ns, true);
    JsonObject y2 = d[String(ns)].to<JsonObject>(); y2["sel"] = p.getString("sel", ""); y2["auto"] = p.getBool("auto", false); y2["recent"] = p.getString("recent", "");
    p.end();
  }
  if (withWifi) {
    p.begin("wifi", true);
    JsonArray w = d["wifi"].to<JsonArray>();
    const int n = p.getUChar("n", 0);
    for (int i = 0; i < n && i < 6; i++) {
      char k[8]; JsonObject o = w.add<JsonObject>();
      snprintf(k, sizeof k, "s%d", i); o["ssid"] = p.getString(k, "");
      snprintf(k, sizeof k, "p%d", i); o["pass"] = p.getString(k, "");
    }
    p.end();
  }
  String out; serializeJsonPretty(d, out);
  server.sendHeader("Content-Disposition", "attachment; filename=superspot-backup.json");
  server.send(200, "application/json", out);
}

static void handleRestore() {
  if (!strictAuth()) return;
  JsonDocument d;
  if (deserializeJson(d, server.arg("plain"))) return bad("that is not a valid backup file");
  if (!d["hotspot"].is<JsonObject>()) return bad("that is not a SuperSpot backup");
  Preferences p;
  JsonObjectConst h = d["hotspot"];
  p.begin("hotspot", false);
  if (!h["mode"].isNull()) p.putUChar("mode", h["mode"].as<uint8_t>());
  if (!h["pwr"].isNull()) p.putUChar("pwr", h["pwr"].as<uint8_t>());
  if (!h["freq"].isNull()) p.putUInt("freq", h["freq"].as<uint32_t>());
  if (!h["rxoff"].isNull()) p.putInt("rxoff", h["rxoff"].as<int>());
  if (!h["rxoffo"].isNull()) p.putInt("rxoffo", h["rxoffo"].as<int>());
  if (!h["rxoffn"].isNull()) p.putInt("rxoffn", h["rxoffn"].as<int>());
  if (!h["rxoffd"].isNull()) p.putInt("rxoffd", h["rxoffd"].as<int>());
  if (!h["rxoffp"].isNull()) p.putInt("rxoffp", h["rxoffp"].as<int>());
  if (!h["rxoffm"].isNull()) p.putInt("rxoffm", h["rxoffm"].as<int>());
  p.end();
  if (d["screen"].is<JsonObject>()) { JsonObjectConst sc = d["screen"]; screen::setDay(sc["day"] | 100); screen::setDim(sc["dim"] | 20); screen::setNight(sc["night"] | 5); screen::setIdleS(sc["idle"] | 0); screen::setNightOn(sc["night_on"] | false); screen::setAlertOn(sc["alert"] | true); }
  if (d["profiles"].is<JsonArray>()) { for (JsonObjectConst po : d["profiles"].as<JsonArrayConst>()) { profiles::Profile p; memset(&p, 0, sizeof p); strlcpy(p.name, po["name"] | "", sizeof p.name); p.mode = po["mode"] | 1; p.hz = po["hz"] | 434800000UL; p.pwr = po["pwr"] | 50; strlcpy(p.link, po["link"] | "", sizeof p.link); strlcpy(p.ssid, po["ssid"] | "", sizeof p.ssid); profiles::save(p); } }
  if (d["presets"].is<JsonArray>()) { for (JsonObjectConst po : d["presets"].as<JsonArrayConst>()) presets::save(po["name"] | "", po["hz"] | 0, po["pwr"] | 50); }
  if (d["dextra"].is<JsonObject>()) {
    JsonObjectConst x = d["dextra"]; p.begin("dextra", false);
    p.putString("name", x["name"] | ""); p.putString("mod", x["mod"] | "D"); p.putUChar("proto", x["proto"] | 0); p.putBool("auto", x["auto"] | false); p.putString("recent", x["recent"] | "");
    p.end();
  }
  if (d["ysfnet"].is<JsonObject>()) {
    JsonObjectConst y = d["ysfnet"]; p.begin("ysfnet", false);
    p.putBool("fcs", y["fcs"] | false); p.putUInt("id", y["id"] | 0); p.putInt("num", y["num"] | 0); p.putInt("room", y["room"] | 1); p.putBool("auto", y["auto"] | false); p.putString("recent", y["recent"] | "");
    p.end();
  }
  for (int s = dv::SEL_P25; s <= dv::SEL_M17; s++) {
    char ns[8]; snprintf(ns, sizeof ns, "dv%d", s);
    if (!d[ns].is<JsonObject>()) continue;
    JsonObjectConst y2 = d[ns]; p.begin(ns, false);
    p.putString("sel", y2["sel"] | ""); p.putBool("auto", y2["auto"] | false); p.putString("recent", y2["recent"] | "");
    p.end();
  }
  if (d["wifi"].is<JsonArray>()) {
    JsonArrayConst w = d["wifi"]; p.begin("wifi", false);
    int n = 0;
    for (JsonObjectConst o : w) { if (n >= 6) break; char k[8]; snprintf(k, sizeof k, "s%d", n); p.putString(k, o["ssid"] | ""); snprintf(k, sizeof k, "p%d", n); p.putString(k, o["pass"] | ""); n++; }
    p.putUChar("n", n); p.end();
  }
  ok("settings restored, rebooting");
  rebootAt = millis() + 1200;
}

// ── firmware upload (OTA) ──
static bool otaOk = false, otaAllowed = false; static char otaMsg[80] = "";
static void otaUpload() {
  HTTPUpload& up = server.upload();
  if (up.status == UPLOAD_FILE_START) {
    otaOk = false; otaMsg[0] = 0;
    otaAllowed = secured() && server.authenticate(wUser.c_str(), wPass.c_str());
    if (!otaAllowed) { snprintf(otaMsg, sizeof otaMsg, "not allowed (a web password is required)"); return; }
    Serial.printf("[ota] receiving %s\n", up.filename.c_str());
    if (!Update.begin(UPDATE_SIZE_UNKNOWN)) { snprintf(otaMsg, sizeof otaMsg, "cannot start: %s", Update.errorString()); otaAllowed = false; }
  } else if (up.status == UPLOAD_FILE_WRITE) {
    esp_task_wdt_reset();
    if (otaAllowed && Update.write(up.buf, up.currentSize) != up.currentSize) { snprintf(otaMsg, sizeof otaMsg, "write failed: %s", Update.errorString()); otaAllowed = false; Update.abort(); }
  } else if (up.status == UPLOAD_FILE_END) {
    if (otaAllowed) { otaOk = Update.end(true); if (!otaOk) snprintf(otaMsg, sizeof otaMsg, "firmware rejected: %s", Update.errorString()); }
    Serial.printf("[ota] %lu bytes, %s\n", (unsigned long)up.totalSize, otaOk ? "installed" : otaMsg);
  } else if (up.status == UPLOAD_FILE_ABORTED) { Update.abort(); otaOk = false; snprintf(otaMsg, sizeof otaMsg, "upload aborted"); }
}
static void otaDone() {
  if (!strictAuth()) return;
  if (!otaOk) return bad(otaMsg[0] ? otaMsg : "update failed");
  ok("firmware installed, rebooting"); rebootAt = millis() + 1200;
}

// ── modem (MMDVM hat) firmware upload ──
// The whole file is collected in PSRAM first. POST /api/modem?check=1 only checks it; without check it is written to the modem
// through the STM32 bootloader (src/modem/boottest.cpp), which blocks the unit for about half a minute.
static const size_t MOD_MAX = 64 * 1024;
static uint8_t* modBuf = nullptr; static size_t modLen = 0; static char modMsg[80] = "";
static void modFree() { free(modBuf); modBuf = nullptr; modLen = 0; }
static void modUpload() {
  HTTPUpload& up = server.upload();
  if (up.status == UPLOAD_FILE_START) {
    modFree(); modMsg[0] = 0;
    if (!(secured() && server.authenticate(wUser.c_str(), wPass.c_str()))) { snprintf(modMsg, sizeof modMsg, "not allowed (a web password is required)"); return; }
    modBuf = (uint8_t*)ps_malloc(MOD_MAX);
    if (!modBuf) snprintf(modMsg, sizeof modMsg, "out of memory");
  } else if (up.status == UPLOAD_FILE_WRITE) {
    esp_task_wdt_reset();
    if (!modBuf) return;
    if (modLen + up.currentSize > MOD_MAX) { modFree(); snprintf(modMsg, sizeof modMsg, "file rejected: larger than the modem's 64 KB"); return; }
    memcpy(modBuf + modLen, up.buf, up.currentSize); modLen += up.currentSize;
  } else if (up.status == UPLOAD_FILE_ABORTED) { modFree(); snprintf(modMsg, sizeof modMsg, "upload aborted"); }
}
// The firmware's own description text ("MMDVM_HS_Hat-v1.5.2 20201108 14.7456MHz ..."), to show before writing.
static void modDescribe(const uint8_t* d, size_t len, char* out, size_t outSize) {
  out[0] = 0;
  for (size_t i = 0; i + 14 < len; i++) {
    if (memcmp(d + i, "MMDVM_HS_Hat-v", 14)) continue;
    size_t n = 0;
    while (n < outSize - 1 && i + n < len && d[i + n] >= 0x20 && d[i + n] < 0x7F) { out[n] = (char)d[i + n]; n++; }
    out[n] = 0; return;
  }
}
static void modDone() {
  if (!strictAuth()) { modFree(); return; }
  if (!modBuf || !modLen) { modFree(); return bad(modMsg[0] ? modMsg : "no file received"); }
  const char* why = boottest::checkImage(modBuf, modLen);
  if (why) { char m[120]; snprintf(m, sizeof m, "file rejected: %s", why); modFree(); return bad(m); }
  if (server.arg("check") == "1") {
    char d[90]; modDescribe(modBuf, modLen, d, sizeof d); modFree();
    return ok(d[0] ? d : "version text not found");
  }
  Serial.printf("[web] modem firmware write: %u bytes\n", (unsigned)modLen);
  const bool good = boottest::flashImage(modBuf, modLen);
  modFree();
  if (good) ok("modem firmware written and verified");
  else bad("modem write FAILED: see the Live log. The modem may not work until a write succeeds; keep the power on and try again.", 500);
}

// ── WebSocket push (port 81) ──
static const uint32_t WS_SEND_LIMIT_MS = 500;              // a page that cannot take a message in this time is dropped (it reconnects by itself)
static bool sockSend(int fd, const uint8_t* d, size_t n, uint32_t start, int flags) {
  while (n) {
    const int r = send(fd, d, n, MSG_DONTWAIT | flags);
    if (r > 0) { d += r; n -= r; continue; }
    if (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK) return false;
    if (millis() - start >= WS_SEND_LIMIT_MS) return false;
    delay(5);
  }
  return true;
}
static void wsSend(uint8_t num, const String& s) {            // one text frame (server frames are not masked)
  const int fd = ws.fdOf(num);
  const size_t n = s.length();
  if (fd < 0 || n > 0xFFFF) return;
  uint8_t h[4] = { 0x81, (uint8_t)n }; size_t hn = 2;
  if (n > 125) { h[1] = 126; h[2] = n >> 8; h[3] = n & 0xFF; hn = 4; }
  const uint32_t start = millis();
  if (sockSend(fd, h, hn, start, MSG_MORE) && sockSend(fd, (const uint8_t*)s.c_str(), n, start, 0)) return;
  const int err = (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : errno;
  const String ip = ws.remoteIP(num).toString();
  wsAuthed[num] = false;
  ws.drop(num);
  Serial.printf("[web] dropped a page that stopped receiving (%s, slot %u, %u bytes, %s %d)\n", ip.c_str(), num, (unsigned)n, err ? "socket error" : "waited ms", err ? err : (int)(millis() - start));
}
static void wsEvent(uint8_t num, WStype_t type, uint8_t* payload, size_t len) {
  if (num >= WEBSOCKETS_SERVER_CLIENT_MAX) return;
  if (type == WStype_DISCONNECTED || type == WStype_CONNECTED) wsAuthed[num] = false;
  else if (type == WStype_TEXT && len > 5 && !strncmp((const char*)payload, "auth ", 5)) {
    if (!strcmp((const char*)payload + 5, wsToken)) {
      wsAuthed[num] = true;
      { String st = stateJson(); wsSend(num, st); }
      char* buf = getScratch(); uint32_t next = 0; const uint32_t tot = logtee::total();
      const size_t n = logtee::copySince(tot > 2800 ? tot - 2800 : 0, buf, 3000, &next);       // the tail of the log, to fill the log tab
      String o = "{\"log\":\""; o += escLog(buf, n); o += "\",\"reset\":true}"; wsSend(num, o);
    } else ws.disconnect(num);
  }
}
static void wsBroadcast(String s) { for (int i = 0; i < WEBSOCKETS_SERVER_CLIENT_MAX; i++) if (wsAuthed[i] && ws.clientIsConnected(i)) wsSend(i, s); }
static bool wsAny() { for (int i = 0; i < WEBSOCKETS_SERVER_CLIENT_MAX; i++) if (wsAuthed[i] && ws.clientIsConnected(i)) return true; return false; }

static void handleLogin() {
  if (secured() && !credOk()) { server.requestAuthentication(BASIC_AUTH, "SuperSpot"); return; }   // changing an existing login needs the current one
  String u = server.arg("user"), pw = server.arg("pass");
  u.trim();
  if (u.length() < 1 || u.length() > 24) return bad("user name: 1 to 24 characters");
  for (size_t i = 0; i < u.length(); i++) { const char ch = u[i]; if (!isalnum((unsigned char)ch) && ch != '_' && ch != '-' && ch != '.') return bad("user name: letters, digits, _ - . only"); }
  if (pw.length() < 6 || pw.length() > 40) return bad("password: 6 to 40 characters");
  Preferences p; p.begin("web", false); p.putString("user", u); p.putString("pass", pw); p.end();
  wUser = u; wPass = pw;
  Serial.println("[web] login changed");
  ok("login changed: the browser will ask for the new one");
}

static void handleLabel() {   // the free-text label shown next to the hotspot name; empty = follow the linked reflector
  if (secured() && !credOk()) { server.requestAuthentication(BASIC_AUTH, "SuperSpot"); return; }
  String t = server.arg("label"); t.trim();
  if (t.length() > 24) return bad("label: at most 24 characters");
  for (size_t i = 0; i < t.length(); i++) { const char ch = t[i]; if (ch < 32 || ch > 126 || strchr("<>\"\\", ch)) return bad("label: plain characters only, no < > quotes or backslash"); }
  devname::saveLabel(t); devLabel = t;
  ok(t.length() ? "label saved" : "label cleared: it now shows the linked reflector");
}
static void handleName() {
  if (secured() && !credOk()) { server.requestAuthentication(BASIC_AUTH, "SuperSpot"); return; }
  String n = server.arg("name"); n.trim();
  if (n.length() < 1 || n.length() > 24) return bad("name: 1 to 24 characters");
  for (size_t i = 0; i < n.length(); i++) { const char ch = n[i]; if (!isalnum((unsigned char)ch) && ch != ' ' && ch != '_' && ch != '-' && ch != '.') return bad("name: letters, digits, space _ - . only"); }
  devname::save(n);
  Serial.printf("[web] device name set to %s\n", n.c_str());
  ok("name saved: restarting to use it as the host name");
  rebootAt = millis() + 1500;
}

static bool plainText(const String& t, size_t maxLen) {
  if (t.length() > maxLen) return false;
  for (size_t i = 0; i < t.length(); i++) { const char ch = t[i]; if (ch < 32 || ch > 126 || strchr("<>\"\\", ch)) return false; }
  return true;
}
static void handleStation() {   // your callsign, locator and position: saved in flash, no recompile needed
  if (secured() && !credOk()) { server.requestAuthentication(BASIC_AUTH, "SuperSpot"); return; }
  String call = server.arg("call"); call.trim(); call.toUpperCase();
  if (call.length() < 3 || call.length() > 10) return bad("callsign: 3 to 10 characters");
  bool digit = false;
  for (size_t i = 0; i < call.length(); i++) { const char ch = call[i]; if (isdigit((unsigned char)ch)) digit = true; if (!isalnum((unsigned char)ch) && ch != '/') return bad("callsign: letters, digits and / only"); }
  if (!digit || call == "N0CALL") return bad("callsign: enter your own callsign");
  String loc = server.arg("loc"); loc.trim(); loc.toUpperCase();
  if (loc.length() != 4 && loc.length() != 6) return bad("locator: 4 or 6 characters, for example IO91WM");
  for (size_t i = 0; i < loc.length(); i++) { const char ch = loc[i]; const bool want_letter = (i < 2) || (i >= 4); if (want_letter ? !(ch >= 'A' && ch <= 'X') : !isdigit((unsigned char)ch)) return bad("locator: for example IO91WM"); }
  const double lat = server.arg("lat").toDouble(), lon = server.arg("lon").toDouble();
  if (lat < -90 || lat > 90 || lon < -180 || lon > 180) return bad("position: latitude -90 to 90, longitude -180 to 180 (south and west negative)");
  String place = server.arg("place"), country = server.arg("country"); place.trim(); country.trim();
  if (!plainText(place, 20) || !plainText(country, 19)) return bad("town and country: plain characters, at most 20 and 19");
  devname::saveStation(call, loc, lat, lon, place, country);
  Serial.printf("[web] station set: %s %s\n", call.c_str(), loc.c_str());
  ok("saved: restarting to use the new callsign");
  rebootAt = millis() + 1500;
}

static void handleDmrNet() {   // the DMR network login (server, port, password): saved in flash. The password is never sent back to the browser.
  if (secured() && !credOk()) { server.requestAuthentication(BASIC_AUTH, "SuperSpot"); return; }
  String host = server.arg("host"); host.trim();
  if (!host.length()) { dmrnet::saveNetwork("", 0, "", "", ""); ok("saved network removed: restarting"); rebootAt = millis() + 1500; return; }
  if (host.length() > 63) return bad("server: at most 63 characters");
  for (size_t i = 0; i < host.length(); i++) { const char ch = host[i]; if (!isalnum((unsigned char)ch) && ch != '.' && ch != '-') return bad("server: a host name or IP address, without http:// or a port"); }
  const long port = server.arg("port").toInt();
  if (port < 1 || port > 65535) return bad("port: 1 to 65535 (usually 62031)");
  String pass = server.arg("pass");
  if (!pass.length()) {                                            // keep the current password only for the same server, so it cannot be redirected
    if (!host.equalsIgnoreCase(dmrnet::host()) || !dmrnet::hasPassword()) return bad("password: type the network password");
    pass = dmrnet::savedPassword();
  }
  String name = server.arg("name"), opts = server.arg("options"); name.trim(); opts.trim();
  if (!plainText(pass, 64) || !plainText(name, 39) || !plainText(opts, 159)) return bad("plain characters only (password 64, name 39, options 159 at most)");
  dmrnet::saveNetwork(host.c_str(), (uint16_t)port, pass.c_str(), opts.c_str(), name.c_str());
  Serial.printf("[web] DMR network set: %s:%ld\n", host.c_str(), port);
  ok("saved: restarting to use the new DMR network");
  rebootAt = millis() + 1500;
}

static void handleEssid() {
  if (secured() && !credOk()) { server.requestAuthentication(BASIC_AUTH, "SuperSpot"); return; }
  String d = server.arg("dmrid"); d.trim();                               // optional: your own DMR ID (6-7 digits); empty = leave as is
  if (d.length()) {
    if (d.length() < 6 || d.length() > 7) return bad("DMR ID: 6 or 7 digits");
    for (size_t i = 0; i < d.length(); i++) if (!isdigit((unsigned char)d[i])) return bad("DMR ID: 6 or 7 digits");
    devname::saveDmrId((uint32_t)d.toInt());
    Serial.printf("[web] DMR ID set to %s\n", d.c_str());
  }
  String a = server.arg("essid"); a.trim();
  if (!a.length() || a.length() > 2) return bad("ESSID: a number from 0 to 99");
  for (size_t i = 0; i < a.length(); i++) if (!isdigit((unsigned char)a[i])) return bad("ESSID: a number from 0 to 99");
  devname::saveEssid(a.toInt());
  Serial.printf("[web] DMR ESSID set to %d\n", (int)a.toInt());
  ok("saved: restarting to log in to the DMR network with the new ID");
  rebootAt = millis() + 1500;
}

void resetLogin() {                                                      // serial W: forget the saved login (back to web_secrets.h, or none)
  Preferences p; p.begin("web", false); p.clear(); p.end();
  loadLogin();
  Serial.printf("[web] saved login cleared; %s\n", secured() ? "the login is admin / admin again" : "the web UI is now open (no password)");
}

void begin() {
  loadLogin();
  devDisp = devname::display(HOSTNAME); devHost = devname::host(HOSTNAME); devLabel = devname::label();
  snprintf(wsToken, sizeof wsToken, "%08lx%08lx", (unsigned long)esp_random(), (unsigned long)esp_random());
  server.on("/", HTTP_GET, []() {
    if (!authorised()) return;
    server.sendHeader("Content-Encoding", "gzip"); server.sendHeader("Cache-Control", "no-cache");
    server.send_P(200, "text/html", (const char*)WEBPAGE_GZ, WEBPAGE_GZ_LEN);
  });
  server.on("/manifest.json", HTTP_GET, []() {                         // lets a phone install the page as an app (Add to Home screen)
    server.send(200, "application/manifest+json", "{\"name\":\"SuperSpot\",\"short_name\":\"SuperSpot\",\"start_url\":\"/\",\"display\":\"standalone\",\"background_color\":\"#03060d\",\"theme_color\":\"#14346c\",\"icons\":[{\"src\":\"/icon.svg\",\"sizes\":\"any\",\"type\":\"image/svg+xml\",\"purpose\":\"any\"}]}");
  });
  server.on("/icon.svg", HTTP_GET, []() {
    server.sendHeader("Cache-Control", "max-age=86400");
    server.send(200, "image/svg+xml", "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 64 64'><rect width='64' height='64' rx='12' fill='#14346c'/><circle cx='32' cy='38' r='5' fill='#f0cd19'/><path d='M20 30a17 17 0 0 1 24 0M14 24a26 26 0 0 1 36 0' stroke='#40d3e6' stroke-width='4' fill='none' stroke-linecap='round'/><rect x='29' y='40' width='6' height='16' rx='2' fill='#e8eefc'/></svg>");
  });
  server.on("/api/calls", HTTP_GET, []() {                              // call history (JSON, or CSV with ?csv=1), newest first, streamed
    if (!authorised()) return;
    const bool csv = server.hasArg("csv");
    int n = server.hasArg("n") ? server.arg("n").toInt() : 200; if (n < 1) n = 1; if (n > 2000) n = 2000;
    struct Ctx { bool csv; bool first; } cx = { csv, true };
    server.setContentLength(CONTENT_LENGTH_UNKNOWN);
    if (csv) server.sendHeader("Content-Disposition", "attachment; filename=superspot-calls.csv");
    server.send(200, csv ? "text/csv" : "application/json", "");
    server.sendContent(csv ? "utc,mode,source,call,suffix,to,via,frames,dbm\r\n" : "[");
    calllog::each(n, [](const calllog::Rec& r, void* p) {
      Ctx* c = (Ctx*)p; char b[220]; const char* md = heardModeName(r.mode); const char* sc = (r.src & 0x0F) == 0 ? "RF" : (r.src & 0x0F) == 1 ? "REF" : "NET"; char to[16]; calllog::toText(r, to, sizeof to);
      if (c->csv) { char ts[24] = ""; if (r.epoch) { time_t t = r.epoch; struct tm tm; gmtime_r(&t, &tm); strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", &tm); }
        snprintf(b, sizeof b, "%s,%s,%s,%s,%s,%s,%s,%u,%d\r\n", ts, md, sc, r.call, r.sfx, to, r.via, r.frames, r.rssi); }
      else snprintf(b, sizeof b, "%s{\"t\":%lu,\"mode\":\"%s\",\"src\":\"%s\",\"call\":\"%s\",\"sfx\":\"%s\",\"to\":\"%s\",\"via\":\"%s\",\"frames\":%u,\"rssi\":%d}", c->first ? "" : ",", (unsigned long)r.epoch, md, sc, r.call, r.sfx, to, r.via, r.frames, r.rssi);
      c->first = false; server.sendContent(b);
    }, &cx);
    if (!csv) server.sendContent("]");
    server.sendContent("");
  });
  server.on("/api/state", HTTP_GET, []() { if (authorised()) sendJson(stateJson()); });
  server.on("/api/ws_token", HTTP_GET, []() { if (authorised()) sendJson(String("{\"token\":\"") + wsToken + "\"}"); });
  server.on("/api/cmd", HTTP_POST, handleCmd);
  server.on("/api/login", HTTP_POST, handleLogin);
  server.on("/api/name", HTTP_POST, handleName);
  server.on("/api/label", HTTP_POST, handleLabel);
  server.on("/api/essid", HTTP_POST, handleEssid);
  server.on("/api/station", HTTP_POST, handleStation);
  server.on("/api/dmrnet", HTTP_POST, handleDmrNet);
  server.on("/api/wifi", HTTP_GET, handleWifi);
  server.on("/api/hosts", HTTP_GET, handleHosts);
  server.on("/api/hostdb", HTTP_GET, []() { if (authorised()) sendJson(hostdb::statusJson()); });
  server.on("/api/log", HTTP_GET, handleLog);
  server.on("/api/screen.bmp", HTTP_GET, handleScreen);
  server.on("/api/config", HTTP_GET, handleBackup);
  server.on("/api/restore", HTTP_POST, handleRestore);
  server.on("/api/update", HTTP_POST, otaDone, otaUpload);
  server.on("/api/modem", HTTP_POST, modDone, modUpload);
  server.on("/status", HTTP_GET, handleStatus);                                // small status page with memory figures (no JS)
  server.on("/status.txt", HTTP_GET, handleStatus);
  server.on("/m5status.php", HTTP_GET, []() { sendJson(m5Json()); });          // read-only, no password (ShackDash)
  server.onNotFound([]() {
    if (fromAp()) { server.sendHeader("Location", String("http://") + WiFi.softAPIP().toString() + "/"); server.send(302, "text/plain", ""); return; }   // captive portal
    server.send(404, "text/plain", "not found");
  });
  server.begin();
  ws.begin(); ws.onEvent(wsEvent);
  started = true;
  Serial.printf("[web] server started on port 80, live updates on port 81 (%s)\n", secured() ? "password protected" : "NO password: firmware upload and restore are disabled");
}

void service(uint32_t now) {
  if (!started) return;
  if (wifimgr::connected()) {
    if (!mdnsUp && MDNS.begin(devHost.c_str())) { MDNS.addService("http", "tcp", 80); mdnsUp = true; Serial.printf("[web] http://%s.local/  or  http://%s/\n", devHost.c_str(), wifimgr::ip().toString().c_str()); }
    if (!ntpUp) { configTime(0, 0, "pool.ntp.org", "time.google.com"); ntpUp = true; }
  } else { mdnsUp = false; }
  server.handleClient();
  ws.loop();
  if (rebootAt && (int32_t)(now - rebootAt) >= 0) ESP.restart();

  // push live state (about 4 times a second, only when something other than the clock changed) and new log text
  static uint32_t lastPush = 0, lastLog = 0, lastHash = 0, lastBeat = 0; static uint32_t logPos = 0; static bool logInit = false;
  if (!wsAny()) { logPos = logtee::total(); logInit = true; return; }
  if (!logInit) { logPos = logtee::total(); logInit = true; }
  if (now - lastPush >= 250) {
    lastPush = now;
    String s = stateJson();
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < s.length(); i++) {                       // hash without the changing clock fields (uptime, time)
      if (s.startsWith("\"uptime\":", i) || s.startsWith("\"time\":", i) || s.startsWith("\"heap\":", i)) { while (i < s.length() && s[i] != ',') i++; continue; }
      h = (h ^ (uint8_t)s[i]) * 16777619u;
    }
    if (h != lastHash || now - lastBeat >= 3000) { lastHash = h; lastBeat = now; wsBroadcast(s); }
  }
  if (now - lastLog >= 300) {
    lastLog = now;
    char* buf = getScratch(); uint32_t next = logPos;
    const size_t n = logtee::copySince(logPos, buf, 1400, &next);
    if (n) { String o = "{\"log\":\""; o += escLog(buf, n); o += "\"}"; wsBroadcast(o); logPos = next; }
  }
}

}  // namespace webui
