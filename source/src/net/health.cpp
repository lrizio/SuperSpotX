#include "health.h"
#include <WiFi.h>
#include <WiFiClient.h>
#include <ping/ping_sock.h>
#include <lwip/ip_addr.h>
#include "wifi_mgr.h"
#include "../dstar/dextra.h"
#include "../ysf/ysf_net.h"
#include "../dv/dv_link.h"
#include "../dmr/dmr_net.h"
#include "logtee.h"            // LAST include: from here on Serial is the logging tee (browser log viewer)

namespace health {

static const uint32_t ROUND_MS = 30000;               // time between measurement rounds
static Net     net = Net::UNKNOWN;
static Probe   pGw, pAnchor, pHost;
static char    hostLabel[24] = "";
static volatile uint32_t hostIpRaw = 0;                // set by the main loop
static volatile bool     wantNow = true;
static volatile uint32_t badSinceMs = 0;
static int     httpCode = 0;

Net internet() { return net; }
const char* internetName() {
  switch (net) { case Net::OFFLINE: return "offline"; case Net::OK: return "ok"; case Net::CAPTIVE: return "captive portal"; case Net::NONE: return "no internet"; default: return "unknown"; }
}
const Probe& gateway() { return pGw; }
const Probe& anchor() { return pAnchor; }
const Probe& host() { return pHost; }
const char* hostName() { return hostLabel; }
void checkNow() { wantNow = true; }

int quality() {
  if (net != Net::OK) return 0;
  int worst = 0;
  const Probe* ps[2] = { &pAnchor, &pHost };
  for (const Probe* p : ps) {
    if (p->lossPct < 0) continue;
    const int good = (p == &pHost) ? 350 : 150, fair = (p == &pHost) ? 700 : 400;        // a reflector is usually far away (Australia to the US is about 200 ms)
    int q = (p->rttMs < 0) ? 3 : (p->rttMs < good && p->lossPct <= 5) ? 1 : (p->rttMs < fair && p->lossPct <= 15) ? 2 : 3;
    if (p == &pHost && p->rttMs < 0) q = 0;                // a reflector that does not answer pings (ICMP blocked) says nothing
    if (q > worst) worst = q;
  }
  return worst;
}

// ── ICMP burst through the IDF ping session API ──
struct PingCtx { volatile bool done = false; uint32_t sent = 0, recv = 0, sumMs = 0; };
static void onSuccess(esp_ping_handle_t h, void* a) { PingCtx* c = (PingCtx*)a; uint32_t t = 0; esp_ping_get_profile(h, ESP_PING_PROF_TIMEGAP, &t, sizeof t); c->recv++; c->sumMs += t; }
static void onTimeout(esp_ping_handle_t h, void* a) { (void)h; (void)a; }
static void onEnd(esp_ping_handle_t h, void* a) { PingCtx* c = (PingCtx*)a; uint32_t tr = 0; esp_ping_get_profile(h, ESP_PING_PROF_REQUEST, &tr, sizeof tr); c->sent = tr; c->done = true; }

static void burst(uint32_t ipRaw, Probe& out) {
  if (!ipRaw) { out = Probe(); return; }
  ip_addr_t target; memset(&target, 0, sizeof target);
  target.type = IPADDR_TYPE_V4; target.u_addr.ip4.addr = ipRaw;
  esp_ping_config_t cfg = ESP_PING_DEFAULT_CONFIG();
  cfg.target_addr = target; cfg.count = 3; cfg.interval_ms = 250; cfg.timeout_ms = 1500; cfg.task_stack_size = 3072;
  PingCtx ctx;
  esp_ping_callbacks_t cb; memset(&cb, 0, sizeof cb);
  cb.cb_args = &ctx; cb.on_ping_success = onSuccess; cb.on_ping_timeout = onTimeout; cb.on_ping_end = onEnd;
  esp_ping_handle_t h = nullptr;
  if (esp_ping_new_session(&cfg, &cb, &h) != ESP_OK) return;
  esp_ping_start(h);
  const uint32_t t0 = millis();
  while (!ctx.done && millis() - t0 < 7000) vTaskDelay(pdMS_TO_TICKS(50));
  esp_ping_stop(h); esp_ping_delete_session(h);
  out.at = millis();
  out.lossPct = ctx.sent ? (int)(100 - (100 * ctx.recv) / ctx.sent) : -1;
  out.rttMs = ctx.recv ? (int)(ctx.sumMs / ctx.recv) : -1;
}

// ── captive portal check: a plain HTTP request that must answer 204 with nothing else ──
static int httpCheck() {
  IPAddress ip;
  if (!WiFi.hostByName("connectivitycheck.gstatic.com", ip) || ip == IPAddress(0, 0, 0, 0)) return -2;      // no DNS answer
  WiFiClient c;
  if (!c.connect(ip, 80, 4000)) return -1;
  c.print("GET /generate_204 HTTP/1.1\r\nHost: connectivitycheck.gstatic.com\r\nConnection: close\r\n\r\n");
  const uint32_t t0 = millis();
  while (!c.available() && c.connected() && millis() - t0 < 4000) vTaskDelay(pdMS_TO_TICKS(20));
  char line[48] = ""; int n = 0;
  while (c.available() && n < (int)sizeof line - 1) { char ch = c.read(); if (ch == '\n') break; line[n++] = ch; }
  line[n] = 0; c.stop();
  int code = 0; if (sscanf(line, "HTTP/%*d.%*d %d", &code) != 1) code = 0;
  return code ? code : -3;
}

static void taskFn(void*) {
  uint32_t last = 0;
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(500));
    if (!wifimgr::connected()) { net = Net::OFFLINE; pGw = pAnchor = pHost = Probe(); httpCode = 0; last = 0; continue; }
    const uint32_t now = millis();
    if (!wantNow && last && now - last < ROUND_MS) continue;
    wantNow = false; last = now;

    burst((uint32_t)WiFi.gatewayIP(), pGw);
    burst((uint32_t)IPAddress(1, 1, 1, 1), pAnchor);
    const uint32_t hip = hostIpRaw; burst(hip, pHost);
    httpCode = httpCheck();

    const bool anchorUp = pAnchor.rttMs >= 0;
    Net n;
    if (httpCode == 204) n = Net::OK;
    else if (httpCode > 0) n = Net::CAPTIVE;                                   // an answer, but not the empty 204: a sign-in page or a proxy
    else n = anchorUp ? Net::OK : Net::NONE;                                   // no HTTP answer: trust the ping if it came back
    if (n != net) Serial.printf("[health] internet: %s (http %d, anchor %d ms, gateway %d ms)\n", n == Net::OK ? "ok" : n == Net::CAPTIVE ? "CAPTIVE PORTAL" : "NO INTERNET", httpCode, pAnchor.rttMs, pGw.rttMs);
    net = n;
  }
}

void begin() { xTaskCreatePinnedToCore(taskFn, "health", 4096, nullptr, 1, nullptr, 0); }

void service(uint32_t now) {
  // which host is the unit linked to? (the task measures it)
  IPAddress h(0, 0, 0, 0); const char* label = "";
  static char lb[24];
  if (dextra::linked()) { h = dextra::hostIp(); snprintf(lb, sizeof lb, "%s", dextra::target()); label = lb; }
  else if (ysfnet::linked()) { h = ysfnet::hostIp(); snprintf(lb, sizeof lb, "%.22s", ysfnet::target()); label = lb; }
  else if (dv::active() && dv::active()->linked()) { h = dv::active()->hostIp(); snprintf(lb, sizeof lb, "%.22s", dv::active()->target()); label = lb; }
  else if (dmrnet::connected()) { h = dmrnet::hostIp(); snprintf(lb, sizeof lb, "DMR network"); label = lb; }
  if ((uint32_t)h != hostIpRaw) { hostIpRaw = (uint32_t)h; strlcpy(hostLabel, label, sizeof hostLabel); pHost = Probe(); if (h != IPAddress(0, 0, 0, 0)) wantNow = true; }
  // the Wi-Fi manager moves to another saved network when this one has had no real internet for a while
  const bool bad = (net == Net::CAPTIVE || net == Net::NONE);
  if (bad && !badSinceMs) badSinceMs = now ? now : 1; else if (!bad) badSinceMs = 0;
  wifimgr::reportInternet(!bad, badSinceMs ? now - badSinceMs : 0);
}

}  // namespace health
