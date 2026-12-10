#include "dv_link.h"
#include "../calib.h"
#include <WiFi.h>
#include <esp_heap_caps.h>
#include "config.h"
#include "../app.h"
#include "../modem/mmdvm.h"
#include "../net/wifi_mgr.h"
#include "../dstar/echo.h"
#include "logtee.h"            // LAST include: from here on Serial is the logging tee (browser log viewer)

namespace dv {

static const uint32_t LINK_TIMEOUT_MS = 2500, RETRY_MS = 15000, PREBUFFER_MS = 300, STREAM_GAP_MS = 1500, TX_CAP_MS = 300000UL;
static const int PREBUFFER_FRAMES = 3;

Link::Link(int s, const char* t, hostdb::Set hs, uint16_t lp, uint32_t poll, uint32_t dead)
  : tag(t), mySel(s), hostSet(hs), localPort(lp), pollMs(poll), deadMs(dead) {}

const DvHost* Link::find(const char* id) const {
  int nHosts = 0; const DvHost* hosts = hostdb::dv(hostSet, nHosts);
  for (int i = 0; i < nHosts; i++) if (!strcasecmp(hosts[i].id, id)) return &hosts[i];
  return nullptr;
}

// Turn a typed text into host / port / talkgroup / module and the canonical selection string. Leaves the old target on failure.
bool Link::parse(const char* text) {
  String t = text ? text : ""; t.trim();
  if (!t.length()) { snprintf(msg, sizeof msg, "type a reflector"); return false; }
  if (!isModule()) {
    const int at = t.indexOf('@');
    const String num = at < 0 ? t : t.substring(0, at);
    char* e = nullptr; const unsigned long g = strtoul(num.c_str(), &e, 10);
    if (!num.length() || *e || !g || g > 65535UL) { snprintf(msg, sizeof msg, "type the talkgroup number"); return false; }
    if (at >= 0) {
      const String addr = t.substring(at + 1); const int c = addr.lastIndexOf(':'); const long pt = c > 0 ? addr.substring(c + 1).toInt() : 0;
      if (c <= 0 || c >= 40 || pt < 1 || pt > 65535) { snprintf(msg, sizeof msg, "custom: TG@host:port"); return false; }
      strlcpy(host, addr.substring(0, c).c_str(), sizeof host); port = pt;
      snprintf(sel, sizeof sel, "%lu@%.38s:%u", g, host, port);
    } else {
      char id[12]; snprintf(id, sizeof id, "%lu", g);
      const DvHost* h = find(id);
      if (!h) { snprintf(msg, sizeof msg, "%lu is not in the %s list", g, tag); return false; }
      strlcpy(host, h->host, sizeof host); port = h->port; strlcpy(sel, id, sizeof sel);
    }
    tg = g;
    return true;
  }
  // M17: "<reflector or host:port>[ ]<module letter>"
  const int sp = t.lastIndexOf(' ');
  String left = t; char md = 0;
  if (sp > 0 && (int)t.length() - sp == 2 && isalpha((unsigned char)t[sp + 1])) { left = t.substring(0, sp); md = toupper((unsigned char)t[sp + 1]); }
  left.trim();
  if (left.indexOf(':') > 0) {
    const int c = left.lastIndexOf(':'); const long pt = left.substring(c + 1).toInt();
    if (c >= 40 || pt < 1 || pt > 65535) { snprintf(msg, sizeof msg, "custom: host:port A"); return false; }
    strlcpy(host, left.substring(0, c).c_str(), sizeof host); port = pt; refName[0] = 0;
  } else {
    String u = left; u.toUpperCase();
    if (u.startsWith("M17-")) u = u.substring(4); else if (u.startsWith("M17") && u.length() > 3) u = u.substring(3);
    if (!md && u.length() == 4 && isalpha((unsigned char)u[3])) { md = u[3]; u = u.substring(0, 3); }       // "VK7C"
    const String id = "M17-" + u;
    const DvHost* h = find(id.c_str());
    if (!h) { snprintf(msg, sizeof msg, "%.12s is not in the M17 list", id.c_str()); return false; }
    strlcpy(host, h->host, sizeof host); port = h->port; strlcpy(refName, h->id, sizeof refName);
  }
  if (md) module = md;
  if (refName[0]) snprintf(sel, sizeof sel, "%s %c", refName, module); else snprintf(sel, sizeof sel, "%.38s:%u %c", host, port, module);
  return true;
}

void Link::refreshTarget() {
  if (!sel[0]) { tgt[0] = 0; return; }
  if (isModule()) { strlcpy(tgt, sel, sizeof tgt); return; }
  char id[12]; snprintf(id, sizeof id, "%lu", (unsigned long)tg);
  const DvHost* h = strchr(sel, '@') ? nullptr : find(id);
  if (h && h->name[0]) snprintf(tgt, sizeof tgt, "%s %s", id, h->name); else snprintf(tgt, sizeof tgt, "TG %.44s", sel);
}

bool Link::selectText(const char* text) {
  if (!parse(text)) return false;
  refreshTarget(); prefs.putString("sel", sel); refIp = IPAddress(0, 0, 0, 0);
  if (!isWanted) snprintf(msg, sizeof msg, "selected %s - press LINK", tgt);
  return true;
}

const char* Link::moduleLabel() const {
  static char b[16];
  if (mySel != SEL_M17) return "-";
  snprintf(b, sizeof b, "MODULE: %c", module);
  return b;
}

void Link::cycleModule() {
  if (!isModule()) { snprintf(msg, sizeof msg, "%s has no modules", tag); return; }
  module = module >= 'Z' ? 'A' : module + 1;
  if (!sel[0]) return;
  if (refName[0]) snprintf(sel, sizeof sel, "%s %c", refName, module); else snprintf(sel, sizeof sel, "%.38s:%u %c", host, port, module);
  refreshTarget(); prefs.putString("sel", sel);
  if (!isWanted) snprintf(msg, sizeof msg, "selected %s - press LINK", tgt);
}

void Link::addRecent() {
  int at = -1; for (int i = 0; i < nRecents; i++) if (!strcmp(recents[i], sel)) at = i;
  if (at < 0) { if (nRecents < 8) nRecents++; at = nRecents - 1; }
  for (int i = at; i > 0; i--) strlcpy(recents[i], recents[i - 1], sizeof recents[i]);
  strlcpy(recents[0], sel, sizeof recents[0]);
  String s; for (int i = 0; i < nRecents; i++) { if (i) s += ","; s += recents[i]; }
  prefs.putString("recent", s);
}

const char* Link::recentLabel(int i) const {
  static char b[64];
  if (i < 0 || i >= nRecents) return "";
  if (!isModule() && !strchr(recents[i], '@')) { const DvHost* h = find(recents[i]); snprintf(b, sizeof b, "%s %s", recents[i], h ? h->name : "?"); }
  else strlcpy(b, recents[i], sizeof b);
  return b;
}

void Link::begin() {
  char ns[12]; snprintf(ns, sizeof ns, "dv%d", mySel);
  prefs.begin(ns, false);
  const String s = prefs.getString("sel", "");
  if (s.length() && parse(s.c_str())) { refreshTarget(); snprintf(msg, sizeof msg, "not linked (%s)", tgt); }
  String r = prefs.getString("recent", ""); int start = 0;
  while (start < (int)r.length() && nRecents < 8) {
    int comma = r.indexOf(',', start); if (comma < 0) comma = r.length();
    const String e = r.substring(start, comma); if (e.length()) strlcpy(recents[nRecents++], e.c_str(), sizeof recents[0]);
    start = comma + 1;
  }
  if (sel[0] && prefs.getBool("auto", false)) { isWanted = true; st = St::WAIT_WIFI; snprintf(msg, sizeof msg, "re-linking to %s", tgt); }
}

void Link::sendRaw(const uint8_t* p, int n) { if (!udpOpen) return; udp.beginPacket(refIp, port); udp.write(p, n); udp.endPacket(); }

void Link::toIdle() { if (tx != Tx::IDLE) doneMs = millis(); tx = Tx::IDLE; rCount = 0; netEnded = false; netTimedOutDone = false; netIdle(); }
void Link::endNetTx(const char* why) { if (tx != Tx::IDLE) Serial.printf("[%s] reflector call ended (%s)\n", tag, why); toIdle(); }

bool Link::link() {
  if (!sel[0]) { snprintf(msg, sizeof msg, "pick a reflector first"); return false; }
  if (isWanted) unlink();
  addRecent(); prefs.putBool("auto", true);
  isWanted = true; st = St::WAIT_WIFI; retryAt = 0; tries = 0; refIp = IPAddress(0, 0, 0, 0);
  snprintf(msg, sizeof msg, "linking to %s", tgt);
  Serial.printf("[%s] link requested: %s -> %s:%u\n", tag, tgt, host, port);
  return true;
}

void Link::unlink() {
  endNetTx("unlinked"); rfIdle();
  if (udpOpen && (st == St::LINKED || st == St::LINKING)) { sendGoodbye(); sendGoodbye(); }
  if (udpOpen) { udp.stop(); udpOpen = false; }
  const bool was = isWanted;
  isWanted = false; st = St::OFF;
  if (was) { prefs.putBool("auto", false); Serial.printf("[%s] unlinked\n", tag); }
  snprintf(msg, sizeof msg, "not linked%s%s", tgt[0] ? " " : "", tgt);
}

void Link::startSession() {
  if (!refIp) {
    if (!refIp.fromString(host) && (!WiFi.hostByName(host, refIp) || refIp == IPAddress(0, 0, 0, 0))) {
      refIp = IPAddress(0, 0, 0, 0); snprintf(msg, sizeof msg, "cannot resolve %s", host); st = St::FAILED; retryAt = millis() + RETRY_MS; return;
    }
  }
  if (udpOpen) udp.stop();
  udp.begin(localPort); udpOpen = true;
  tries = 0; st = St::LINKING; stepAt = lastRx = millis(); nextPoll = millis() + pollMs;
  snprintf(msg, sizeof msg, "linking to %s", tgt);
  sendPoll();
  Serial.printf("[%s] poll sent to %s:%u\n", tag, refIp.toString().c_str(), port);
}

void Link::fail(const char* why) {
  Serial.printf("[%s] %s\n", tag, why);
  snprintf(msg, sizeof msg, "%s", why);
  endNetTx("link lost"); if (udpOpen) { udp.stop(); udpOpen = false; }
  st = St::FAILED; retryAt = millis() + RETRY_MS;
}

void Link::linkedUp() {
  if (st != St::LINKING) return;
  st = St::LINKED; lastRx = millis(); nextPoll = lastRx + pollMs;
  snprintf(msg, sizeof msg, "linked to %s", tgt);
  Serial.printf("[%s] LINKED to %s\n", tag, tgt);
}

static const char* txBlock(int sel) {
  if (appModeSel() != sel) return "modem is in another mode";
  if (!mmdvm::modeSupported(sel)) return "hat firmware has no support";
  if (echo::busy()) return "echo busy";
  if (mmdvm::info().cfg != mmdvm::CfgState::DONE) return "modem not configured";
  if ((mmdvm::statusFlags() & 1) || millis() - mmdvm::info().activityMs < 400) return "modem busy (RF activity)";
  return "";
}

static uint8_t heardMode(int sel) { return sel == SEL_P25 ? mmdvm::MODE_P25 : sel == SEL_NXDN ? mmdvm::MODE_NXDN : mmdvm::MODE_M17; }

bool Link::netBegin(const char* src, const char* dst) {
  if (calib::active()) return false;                                                // do not transmit while calibrating
  if (tx != Tx::IDLE || millis() - doneMs < 700) return false;
  if (rfFrames && millis() - lastRfMs < 1000) return false;                         // half duplex: our own radio is talking
  if (!ring) { ring = (Item*)heap_caps_malloc(RING * sizeof(Item), MALLOC_CAP_SPIRAM); if (!ring) return false; }
  call = NetCall(); strlcpy(call.src, src && src[0] ? src : tag, sizeof call.src);
  call.startMs = call.lastMs = hdrMs = lastNetMs = millis();
  rCount = rHead = 0; netEnded = netTimedOutDone = false;
  tx = Tx::BUFFERING;
  mmdvm::pushHeardNet(heardMode(mySel), call.src, "", dst, tgt, "REF");
  Serial.printf("[%s] reflector call from %s to %s\n", tag, call.src, dst);
  return true;
}

void Link::netQueue(uint8_t cmd, const uint8_t* frame, int len) {
  if (tx == Tx::IDLE || tx == Tx::TAIL || !ring || len > (int)sizeof ring[0].d || rCount >= RING) return;
  Item& it = ring[(rHead + rCount) % RING]; it.cmd = cmd; it.len = len; memcpy(it.d, frame, len); rCount++;
}

void Link::updateHeard() { mmdvm::updateHeardNet(call.frames > 65535 ? 65535 : call.frames); }

void Link::rfHeard(const char* src, const char* dst) {
  rfFrames = 1; lastRfMs = millis();
  mmdvm::pushHeardRf(heardMode(mySel), src, dst);
  Serial.printf("[%s] RX call from %s to %s\n", tag, src, dst);
}
void Link::rfCount() { rfFrames++; lastRfMs = millis(); mmdvm::updateHeardRf(heardMode(mySel), rfFrames > 65535 ? 65535 : rfFrames); }

void Link::onRf(uint8_t* d, int len) {
  if (appModeSel() != mySel) return;
  if (tx == Tx::TX || tx == Tx::TAIL) return;                                       // we are transmitting a reflector call
  handleRf(d, len);
}

void Link::serviceTx(uint32_t now) {
  if (tx != Tx::IDLE && tx != Tx::TAIL && !netEnded && !netTimedOutDone && (int32_t)(now - lastNetMs) > (int32_t)STREAM_GAP_MS) {
    netTimedOutDone = true; netTimedOut(); netEnded = true;
  }
  switch (tx) {
    case Tx::IDLE: break;
    case Tx::BUFFERING:
      if (rCount >= PREBUFFER_FRAMES || netEnded || (int32_t)(now - hdrMs) >= (int32_t)PREBUFFER_MS) {
        const char* why = txBlock(mySel);
        if (why[0]) { snprintf(txNote, sizeof txNote, "%s", why); txNoteMs = now; call.txed = false; Serial.printf("[%s] reflector call NOT transmitted: %s\n", tag, why); toIdle(); break; }
        txNote[0] = 0; call.txed = true;
        space = modemSpace(); lastSeq = mmdvm::statusSeq(); txStartMs = now; tx = Tx::TX;
        Serial.printf("[%s] TX to RF starting (%d frames buffered, modem space %d)\n", tag, rCount, space);
      }
      break;
    case Tx::TX:
      if (now - txStartMs > TX_CAP_MS) { endNetTx("5 min cap"); break; }
      if (mmdvm::statusSeq() != lastSeq) { lastSeq = mmdvm::statusSeq(); space = modemSpace(); }
      while (space > 1 && rCount > 0) { mmdvm::sendFrame(ring[rHead].cmd, ring[rHead].d, ring[rHead].len); rHead = (rHead + 1) % RING; rCount--; space--; }
      if (rCount == 0 && netEnded) { tx = Tx::TAIL; tailMs = now; netIdle(); Serial.printf("[%s] reflector call finished (%lu frames)\n", tag, (unsigned long)call.frames); }
      break;
    case Tx::TAIL:
      if ((now - tailMs > 1000 && !(mmdvm::statusFlags() & 1)) || now - tailMs > 6000) toIdle();
      break;
  }
}

void Link::service(uint32_t now) {
  if (txNote[0] && now - txNoteMs > 30000) txNote[0] = 0;
  if (!isWanted) return;
  if (!wifimgr::connected()) {
    if (st != St::WAIT_WIFI) { endNetTx("Wi-Fi lost"); if (udpOpen) { udp.stop(); udpOpen = false; } st = St::WAIT_WIFI; snprintf(msg, sizeof msg, "waiting for Wi-Fi"); }
    return;
  }
  if (st == St::WAIT_WIFI || (st == St::FAILED && (int32_t)(now - retryAt) >= 0)) { if ((int32_t)(now - retryAt) >= 0) startSession(); return; }
  if (st == St::FAILED || st == St::OFF) return;
  for (int k = 0; k < 24 && udp.parsePacket() > 0; k++) {
    uint8_t buf[200]; const int len = udp.read(buf, sizeof buf);
    if (len > 0 && udp.remoteIP() == refIp) handlePacket(buf, len, millis());
    if (!isWanted || st == St::FAILED) return;
  }
  now = millis();                                                                  // the packet handlers stamp with a newer time than ours
  if (st == St::LINKING) {
    if (now - stepAt > LINK_TIMEOUT_MS) { if (++tries >= 4) { fail("no answer from the reflector"); return; } stepAt = now; sendPoll(); }
  } else if (st == St::LINKED) {
    if (pollMs && (int32_t)(now - nextPoll) >= 0) { sendPoll(); nextPoll = now + pollMs; }
    if (now - lastRx > deadMs) { fail("lost the reflector (no answers)"); return; }
    tick(now);
    serviceTx(now);
  }
}

static bool containsNoCase(const char* hay, const char* needle) {
  if (!*needle) return true;
  for (const char* h = hay; *h; h++) { const char* a = h; const char* b = needle; while (*a && *b && toupper((unsigned char)*a) == toupper((unsigned char)*b)) { a++; b++; } if (!*b) return true; }
  return false;
}
String Link::searchJson(const char* q, int maxn) const {
  String out = "["; int n = 0; int nHosts = 0; const DvHost* hosts = hostdb::dv(hostSet, nHosts);
  for (int i = 0; i < nHosts && n < maxn; i++) {
    if (!(containsNoCase(hosts[i].name, q) || containsNoCase(hosts[i].id, q))) continue;
    if (n++) out += ",";
    out += "{\"id\":\""; out += hosts[i].id; out += "\",\"n\":\""; out += hosts[i].name; out += "\"}";
  }
  return out + "]";
}

Link* forSel(int s) { return s == SEL_P25 ? &p25() : s == SEL_NXDN ? &nxdn() : s == SEL_M17 ? &m17() : nullptr; }
Link* active() { return forSel(appModeSel()); }
void beginAll() { p25().begin(); nxdn().begin(); m17().begin(); }
void serviceAll(uint32_t now) { p25().service(now); nxdn().service(now); m17().service(now); }
void unlinkAll() { p25().unlink(); nxdn().unlink(); m17().unlink(); }

}  // namespace dv
