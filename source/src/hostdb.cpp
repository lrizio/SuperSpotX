#include "hostdb.h"
#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <NetworkClientSecure.h>
#include <Preferences.h>
#include <esp_partition.h>
#include <esp_crc.h>
#include <esp_heap_caps.h>
#include <ctype.h>
#include <stdarg.h>
#include <time.h>
#include "config.h"
#include "net/wifi_mgr.h"
#include "modem/mmdvm.h"
#include "dstar/dextra_hosts.h"      // the built-in tables: only this file includes them
#include "ysf/ysf_hosts.h"
#include "dv/dv_hosts.h"
#include "logtee.h"                  // LAST include: from here on Serial is the logging tee (browser log viewer)

namespace hostdb {

// ── layout of the "hosts" partition: two slots of 384 KB. Slot = 4 KB header area + payload of sections [set, 3 pad, u32 length, text]. ──
static const uint32_t SLOT_SIZE = 0x60000, HDR_AREA = 0x1000, PAY_MAX = SLOT_SIZE - HDR_AREA, MAX_FILE = 160 * 1024;
struct SlotHdr { char magic[8]; uint32_t seq, len, crc, nsec, pad[3]; };           // 32 bytes at the start of the slot, written last
struct SecHdr { uint8_t set, p0, p1, p2; uint32_t len; };
static const char MAGIC[8] = { 'S', 'S', 'H', 'O', 'S', 'T', '0', '1' };

static const char* const FILES[NSETS] = { "DExtra_Hosts.txt", "DCS_Hosts.txt", "DPlus_Hosts.txt", "YSF_Hosts.txt", "P25_Hosts.txt", "NXDN_Hosts.txt", "M17_Hosts.txt" };
static const char* const LABEL[NSETS] = { "DExtra", "DCS", "DPlus", "YSF", "P25", "NXDN", "M17" };
static const char* URL_BASE = "https://www.pistar.uk/downloads/", *URL_BASE_PLAIN = "http://www.pistar.uk/downloads/";
extern const uint8_t rootca_crt_bundle_start[] asm("_binary_x509_crt_bundle_start");   // the ESP-IDF root certificate list (Mozilla set), built into the firmware
extern const uint8_t rootca_crt_bundle_end[] asm("_binary_x509_crt_bundle_end");
static const uint32_t WEEK_S = 7 * 86400UL, DAY_S = 86400UL;

struct Tab { void* arr = nullptr; int n = 0; char* pool = nullptr; };
static Tab tabs[NSETS];                        // downloaded tables in use (arr == nullptr: the built-in table is used)
static const esp_partition_t* part = nullptr;
static volatile bool busy = false, pending = false;
static int plainCount = 0;                       // files of the last update that came over plain HTTP
static char msg[112] = "built-in lists";
static uint32_t lastOk = 0, lastTry = 0;       // epoch seconds (0 = never / clock not set)

// ── built-in tables ──
static int builtinCount(int s) {
  switch (s) { case XRF: return N_DEXTRA_HOSTS; case DCS: return N_DCS_HOSTS; case REF: return N_DPLUS_HOSTS; case YSF: return N_YSF_HOSTS;
               case P25: return N_P25_HOSTS; case NXDN: return N_NXDN_HOSTS; default: return N_M17_HOSTS; }
}
static const DvHost* builtinDv(int s) { return s == P25 ? P25_HOSTS : s == NXDN ? NXDN_HOSTS : M17_HOSTS; }

const DextraHost* dextra(Set s, int& n) {
  if (tabs[s].arr) { n = tabs[s].n; return (const DextraHost*)tabs[s].arr; }
  n = builtinCount(s); return s == XRF ? DEXTRA_HOSTS : s == DCS ? DCS_HOSTS : DPLUS_HOSTS;
}
const YsfHost* ysf(int& n) {
  if (tabs[YSF].arr) { n = tabs[YSF].n; return (const YsfHost*)tabs[YSF].arr; }
  n = N_YSF_HOSTS; return YSF_HOSTS;
}
const DvHost* dv(Set s, int& n) {
  if (tabs[s].arr) { n = tabs[s].n; return (const DvHost*)tabs[s].arr; }
  n = builtinCount(s); return builtinDv(s);
}

// ── parsing ──
static bool isIp4(const char* s) {
  int parts = 0; const char* p = s;
  for (;;) {
    if (!isdigit((unsigned char)*p)) return false;
    int v = 0, d = 0; while (isdigit((unsigned char)*p)) { v = v * 10 + (*p - '0'); d++; p++; if (d > 3 || v > 255) return false; }
    parts++; if (*p == '.') { p++; continue; } break;
  }
  return parts == 4 && *p == 0;
}
static bool isHostName(const char* s) {
  size_t n = strlen(s); if (!n || n > 47) return false;
  for (; *s; s++) if (!(isalnum((unsigned char)*s) || *s == '.' || *s == '-' || *s == '_')) return false;
  return true;
}
static bool number(const char* s, uint32_t lo, uint32_t hi, uint32_t& v) {
  if (!*s || strlen(s) > 6) return false;
  uint32_t x = 0; for (const char* p = s; *p; p++) { if (!isdigit((unsigned char)*p)) return false; x = x * 10 + (*p - '0'); }
  if (x < lo || x > hi) return false; v = x; return true;
}
static void cleanName(char* s, size_t maxLen) {                       // the names go into JSON and onto the screen
  for (char* p = s; *p; p++) { if (*p == '"' || *p == '\\') *p = '\''; else if ((uint8_t)*p < 0x20 || (uint8_t)*p > 0x7e) *p = '?'; }
  if (strlen(s) > maxLen) s[maxLen] = 0;
}
static int split(char* line, char delim, char** f, int maxf) {
  int n = 0;
  if (delim) {
    f[n++] = line;
    for (char* p = line; *p && n < maxf; p++) if (*p == delim) { *p = 0; f[n++] = p + 1; }
    return n;
  }
  char* p = line;
  while (*p && n < maxf) {
    while (*p == ' ' || *p == '\t') p++;
    if (!*p) break;
    f[n++] = p;
    while (*p && *p != ' ' && *p != '\t') p++;
    if (*p) *p++ = 0;
  }
  return n;
}
static int cmpName(const void* a, const void* b) { return strcmp(((const DextraHost*)a)->name, ((const DextraHost*)b)->name); }
static int cmpYsf(const void* a, const void* b) { uint32_t x = ((const YsfHost*)a)->id, y = ((const YsfHost*)b)->id; return x < y ? -1 : x > y; }
static int cmpDvNum(const void* a, const void* b) { long x = atol(((const DvHost*)a)->id), y = atol(((const DvHost*)b)->id); return x < y ? -1 : x > y; }
static int cmpDvStr(const void* a, const void* b) { return strcmp(((const DvHost*)a)->id, ((const DvHost*)b)->id); }

// Parse the text of one host file in place (fields are cut out of buf, which then belongs to the table). The table is built in PSRAM.
static bool parseSet(int set, char* buf, Tab& out, int& bad, int& total) {
  size_t ub = 1; for (const char* p = buf; *p; p++) if (*p == '\n') ub++;
  const size_t esz = set <= REF ? sizeof(DextraHost) : set == YSF ? sizeof(YsfHost) : sizeof(DvHost);
  void* arr = heap_caps_malloc(ub * esz, MALLOC_CAP_SPIRAM);
  if (!arr) return false;
  int n = 0; bad = 0; total = 0;
  const DvHost* bi = set >= P25 ? builtinDv(set) : nullptr; const int bn = set >= P25 ? builtinCount(set) : 0;
  char* p = buf;
  while (*p) {
    char* line = p; char* e = strchr(p, '\n'); if (e) { *e = 0; p = e + 1; } else p += strlen(p);
    size_t l = strlen(line); while (l && (line[l - 1] == '\r' || line[l - 1] == ' ' || line[l - 1] == '\t')) line[--l] = 0;
    while (*line == ' ' || *line == '\t') line++;
    if (!*line || *line == '#') continue;
    total++;
    char* f[8]; const int nf = split(line, set == YSF ? ';' : 0, f, 8);
    bool ok = false;
    if ((set == XRF || set == REF) && strncmp(f[0], set == XRF ? "XRF" : "REF", 3)) { total--; continue; }   // the DPlus file also lists repeater gateways (W5FC, DB0xxx..): not reflectors, not errors
    if (set <= REF) {
      if (nf >= 2 && isIp4(f[1])) {
        const size_t nl = strlen(f[0]); bool alnum = nl >= 5 && nl <= 7; for (const char* c = f[0]; *c && alnum; c++) alnum = isalnum((unsigned char)*c) && !islower((unsigned char)*c);
        if (alnum && (set == DCS || (nl == 6 && !strncmp(f[0], set == XRF ? "XRF" : "REF", 3)))) { ((DextraHost*)arr)[n++] = { f[0], f[1] }; ok = true; }
      }
    } else if (set == YSF) {
      uint32_t id, port;
      if (nf >= 5 && number(f[0], 0, 99999, id) && f[1][0] && isIp4(f[3]) && number(f[4], 1, 65535, port)) { cleanName(f[1], 24); ((YsfHost*)arr)[n++] = { id, f[1], f[3], (uint16_t)port }; ok = true; }
    } else {
      uint32_t num, port;
      const bool idOk = set == M17 ? (strlen(f[0]) == 7 && !strncmp(f[0], "M17-", 4) && isalnum((unsigned char)f[0][4]) && isalnum((unsigned char)f[0][5]) && isalnum((unsigned char)f[0][6]))
                                   : (nf >= 1 && number(f[0], 1, 65535, num));
      if (nf >= 3 && idOk && isHostName(f[1]) && number(f[2], 1, 65535, port)) {
        const char* name = "";                                         // the new files carry no names: keep the built-in table's
        for (int i = 0; i < bn; i++) if (!strcmp(bi[i].id, f[0])) { name = bi[i].name; break; }
        ((DvHost*)arr)[n++] = { f[0], name, f[1], (uint16_t)port }; ok = true;
      }
    }
    if (!ok) bad++;
  }
  if (n > 1) {                                                         // sort, drop duplicates of the key
    if (set <= REF) qsort(arr, n, sizeof(DextraHost), cmpName); else if (set == YSF) qsort(arr, n, sizeof(YsfHost), cmpYsf);
    else qsort(arr, n, sizeof(DvHost), set == M17 ? cmpDvStr : cmpDvNum);
    int w = 1;
    for (int r = 1; r < n; r++) {
      bool same;
      if (set <= REF) same = !strcmp(((DextraHost*)arr)[r].name, ((DextraHost*)arr)[w - 1].name);
      else if (set == YSF) same = ((YsfHost*)arr)[r].id == ((YsfHost*)arr)[w - 1].id;
      else same = set == M17 ? !strcmp(((DvHost*)arr)[r].id, ((DvHost*)arr)[w - 1].id) : atol(((DvHost*)arr)[r].id) == atol(((DvHost*)arr)[w - 1].id);
      if (same) continue;
      if (w != r) { if (set <= REF) ((DextraHost*)arr)[w] = ((DextraHost*)arr)[r]; else if (set == YSF) ((YsfHost*)arr)[w] = ((YsfHost*)arr)[r]; else ((DvHost*)arr)[w] = ((DvHost*)arr)[r]; }
      w++;
    }
    n = w;
  }
  out.arr = arr; out.n = n; out.pool = buf;
  return true;
}
// Is a parsed list good enough to replace the one in use? (not nearly empty, not a lot smaller than the built-in one, few bad lines)
static bool acceptable(int set, const Tab& t, int bad, int total) {
  return t.arr && t.n >= 20 && t.n * 2 >= builtinCount(set) && bad * 20 <= total;
}
static void freeTab(Tab& t) { free(t.arr); free(t.pool); t = Tab(); }

static size_t stripText(char* b, size_t len) {                         // drop comment lines, blank lines and CRs: the part worth storing
  char* w = b; const char* r = b; const char* end = b + len;
  while (r < end) {
    const char* e = (const char*)memchr(r, '\n', end - r); if (!e) e = end;
    const char* s = r; while (s < e && (*s == ' ' || *s == '\t' || *s == '\r')) s++;
    if (s < e && *s != '#') { for (const char* c = s; c < e; c++) if (*c != '\r') *w++ = *c; *w++ = '\n'; }
    r = e + 1;
  }
  *w = 0; return w - b;
}

// ── flash slots ──
static bool readSlot(int slot, uint8_t** pay, uint32_t* len, uint32_t* seq) {
  if (!part || part->size < 2 * SLOT_SIZE) return false;
  SlotHdr h; if (esp_partition_read(part, slot * SLOT_SIZE, &h, sizeof h) != ESP_OK) return false;
  if (memcmp(h.magic, MAGIC, 8) || h.len == 0 || h.len > PAY_MAX) return false;
  uint8_t* b = (uint8_t*)heap_caps_malloc(h.len, MALLOC_CAP_SPIRAM); if (!b) return false;
  if (esp_partition_read(part, slot * SLOT_SIZE + HDR_AREA, b, h.len) != ESP_OK || esp_crc32_le(0, b, h.len) != h.crc) { free(b); return false; }
  *pay = b; *len = h.len; *seq = h.seq; return true;
}
static int readBest(uint8_t** pay, uint32_t* len, uint32_t* seq) {     // the valid slot with the highest sequence number, or -1
  SlotHdr h[2]; uint32_t sq[2] = { 0, 0 };
  for (int i = 0; i < 2; i++) { if (part && esp_partition_read(part, i * SLOT_SIZE, &h[i], sizeof h[i]) == ESP_OK && !memcmp(h[i].magic, MAGIC, 8)) sq[i] = h[i].seq; }
  const int first = sq[1] > sq[0] ? 1 : 0;
  for (int k = 0; k < 2; k++) { const int i = k ? 1 - first : first; if (sq[i] && readSlot(i, pay, len, seq)) return i; }
  return -1;
}
// Walk the sections of a payload.
static bool section(const uint8_t* pay, uint32_t len, uint32_t& off, int& set, const char*& text, uint32_t& tl) {
  if (off + sizeof(SecHdr) > len) return false;
  SecHdr s; memcpy(&s, pay + off, sizeof s);
  if (off + sizeof s + s.len > len) return false;
  set = s.set; text = (const char*)pay + off + sizeof s; tl = s.len; off += sizeof s + s.len; return true;
}
static bool writeSlot(const uint8_t* pay, uint32_t len, uint32_t nsec, uint32_t seq, int slot) {
  const uint32_t base = slot * SLOT_SIZE, eraseLen = HDR_AREA + ((len + 4095) & ~4095u);
  for (uint32_t o = 0; o < eraseLen; o += 4096) { if (esp_partition_erase_range(part, base + o, 4096) != ESP_OK) return false; vTaskDelay(2); }
  for (uint32_t o = 0; o < len; o += 4096) { const uint32_t c = len - o < 4096 ? len - o : 4096; if (esp_partition_write(part, base + HDR_AREA + o, pay + o, c) != ESP_OK) return false; vTaskDelay(1); }
  SlotHdr h; memset(&h, 0xFF, sizeof h); memcpy(h.magic, MAGIC, 8); h.seq = seq; h.len = len; h.crc = esp_crc32_le(0, pay, len); h.nsec = nsec;
  return esp_partition_write(part, base, &h, sizeof h) == ESP_OK;
}

// ── loading the stored lists into the tables in use (main loop only) ──
static void loadFlash() {
  Tab nt[NSETS]; uint8_t* pay = nullptr; uint32_t len = 0, seq = 0;
  if (readBest(&pay, &len, &seq) >= 0) {
    uint32_t off = 0; int set; const char* text; uint32_t tl;
    while (section(pay, len, off, set, text, tl)) {
      if (set < 0 || set >= NSETS || nt[set].arr) continue;
      char* b = (char*)heap_caps_malloc(tl + 1, MALLOC_CAP_SPIRAM); if (!b) continue;
      memcpy(b, text, tl); b[tl] = 0;
      Tab t; int bad, total;
      if (parseSet(set, b, t, bad, total) && acceptable(set, t, bad, total)) nt[set] = t;
      else { if (t.arr) free(t.arr); free(b); Serial.printf("[hostdb] stored %s list rejected\n", LABEL[set]); }
    }
    free(pay);
  }
  Tab old[NSETS]; for (int i = 0; i < NSETS; i++) { old[i] = tabs[i]; tabs[i] = nt[i]; }
  for (int i = 0; i < NSETS; i++) freeTab(old[i]);
  int k = 0; for (int i = 0; i < NSETS; i++) if (tabs[i].arr) k++;
  Serial.printf("[hostdb] %d of %d lists from flash\n", k, NSETS);
}

// ── the download task ──
static void setMsg(const char* fmt, ...) { va_list ap; va_start(ap, fmt); vsnprintf(msg, sizeof msg, fmt, ap); va_end(ap); }

static void updTask(void*) {
  Preferences pf; pf.begin("hostdb", false);
  const bool clockOk = time(nullptr) > 1700000000;
  if (clockOk) { lastTry = (uint32_t)time(nullptr); pf.putUInt("try", lastTry); }
  uint8_t* oldPay = nullptr; uint32_t oldLen = 0, oldSeq = 0;
  const int oldSlot = readBest(&oldPay, &oldLen, &oldSeq);
  const char* oldText[NSETS] = {}; uint32_t oldTl[NSETS] = {};
  if (oldSlot >= 0) { uint32_t off = 0; int set; const char* text; uint32_t tl; while (section(oldPay, oldLen, off, set, text, tl)) if (set >= 0 && set < NSETS) { oldText[set] = text; oldTl[set] = tl; } }
  char* newTxt[NSETS] = {}; uint32_t newLen[NSETS] = {}; String newEtag[NSETS];
  int nNew = 0, nSame = 0, nFail = 0;
  { IPAddress ip; const bool r = WiFi.hostByName("www.pistar.uk", ip); Serial.printf("[hostdb] DNS www.pistar.uk: %s %s, clock %ld\n", r ? "ok" : "FAILED", ip.toString().c_str(), (long)time(nullptr)); }
  {
    bool tlsOk = true; int nPlain = 0;                                   // HTTPS first; plain HTTP only if the unit has too little RAM for TLS (never after a certificate error)
    WiFiClient wc; NetworkClientSecure sc; sc.setTimeout(15); sc.setCACertBundle(rootca_crt_bundle_start, rootca_crt_bundle_end - rootca_crt_bundle_start);                         // certificate checked against the built-in root list
    HTTPClient http; http.setConnectTimeout(8000); http.setTimeout(15000); http.setReuse(true);
    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS); http.setUserAgent("SuperSpotX/" FW_VERSION " (hotspot host lists)");
    const char* hk[] = { "ETag" }; http.collectHeaders(hk, 1);
    for (int s = 0; s < NSETS; s++) {
      setMsg("downloading %s (%d of %d)", LABEL[s], s + 1, (int)NSETS);
      char key[4]; snprintf(key, sizeof key, "e%d", s);
      const String etag = oldText[s] ? pf.getString(key, "") : String("");
      int code = -1;
      for (int attempt = 0; attempt < 2; attempt++) {
        const bool tls = tlsOk;
        const String url = String(tls ? URL_BASE : URL_BASE_PLAIN) + FILES[s];
        const bool began = tls ? http.begin(sc, url) : http.begin(wc, url);
        if (!began) { Serial.printf("[hostdb] %s: begin failed\n", LABEL[s]); break; }
        if (etag.length()) http.addHeader("If-None-Match", etag);
        code = http.GET();
        if (code >= 0) { if (!tls) nPlain++; break; }
        char em[100] = ""; const int le = sc.lastError(em, sizeof em);
        Serial.printf("[hostdb] %s: %s connect error (%d) %s\n", LABEL[s], tls ? "TLS" : "HTTP", le, em);
        http.end();
        if (tls && le == -0x7F00) { tlsOk = false; Serial.println("[hostdb] not enough free RAM for TLS: using plain HTTP for these public lists"); continue; }   // MBEDTLS_ERR_SSL_ALLOC_FAILED
        break;
      }
      if (code == 304) { nSame++; Serial.printf("[hostdb] %s: unchanged\n", LABEL[s]); http.end(); continue; }
      bool good = false;
      if (code == 200 && http.getSize() <= (int)MAX_FILE) {
        String body = http.getString();
        const size_t bl = body.length();
        if (bl > 100 && bl <= MAX_FILE) {
          char* b = (char*)heap_caps_malloc(bl + 1, MALLOC_CAP_SPIRAM);
          if (b) {
            memcpy(b, body.c_str(), bl); b[bl] = 0;
            const size_t sl = stripText(b, bl);
            char* dup = (char*)heap_caps_malloc(sl + 1, MALLOC_CAP_SPIRAM);
            if (dup) {
              memcpy(dup, b, sl + 1);
              Tab t; int bad = 0, total = 0;
              const bool pr = parseSet(s, dup, t, bad, total);
              good = pr && acceptable(s, t, bad, total);
              Serial.printf("[hostdb] %s: %d entries, %d bad of %d lines, built-in %d -> %s\n", LABEL[s], t.arr ? t.n : 0, bad, total, builtinCount(s), good ? "ok" : "REJECTED");
              if (t.arr) free(t.arr); free(dup);
            }
            if (good) { newTxt[s] = b; newLen[s] = sl; newEtag[s] = http.header("ETag"); nNew++; } else free(b);
          }
        }
      } else Serial.printf("[hostdb] %s: HTTP %d (%s)\n", LABEL[s], code, code < 0 ? HTTPClient::errorToString(code).c_str() : "");
      if (!good) nFail++;
      http.end();
    }
    http.end(); sc.stop(); wc.stop(); plainCount = nPlain;
  }
  if (nNew == 0) {
    if (nFail == 0) { setMsg("lists are up to date"); if (clockOk) { lastOk = lastTry; pf.putUInt("ok", lastOk); } }
    else setMsg("update failed (%d of %d lists), keeping the current lists", nFail, (int)NSETS);
  } else {
    uint32_t total = 0, nsec = 0;
    for (int s = 0; s < NSETS; s++) { const uint32_t l = newTxt[s] ? newLen[s] : oldText[s] ? oldTl[s] : 0; if (l) { total += sizeof(SecHdr) + l; nsec++; } }
    uint8_t* pay = total && total <= PAY_MAX ? (uint8_t*)heap_caps_malloc(total, MALLOC_CAP_SPIRAM) : nullptr;
    bool wrote = false;
    if (pay) {
      uint32_t o = 0;
      for (int s = 0; s < NSETS; s++) {
        const char* t = newTxt[s] ? newTxt[s] : oldText[s]; const uint32_t l = newTxt[s] ? newLen[s] : oldTl[s]; if (!t || !l) continue;
        SecHdr h = {}; h.set = s; h.len = l; memcpy(pay + o, &h, sizeof h); memcpy(pay + o + sizeof h, t, l); o += sizeof h + l;
      }
      setMsg("saving the new lists");
      const int target = oldSlot < 0 ? 0 : 1 - oldSlot; const uint32_t seq = oldSlot < 0 ? 1 : oldSeq + 1;
      wrote = writeSlot(pay, total, nsec, seq, target);
      if (wrote) { uint8_t* chk = nullptr; uint32_t cl = 0, cs = 0; wrote = readSlot(target, &chk, &cl, &cs) && cs == seq; free(chk); }   // read it back
      free(pay);
    }
    if (wrote) {
      for (int s = 0; s < NSETS; s++) if (newTxt[s]) { char key[4]; snprintf(key, sizeof key, "e%d", s); pf.putString(key, newEtag[s]); }
      if (clockOk && nFail == 0) { lastOk = lastTry; pf.putUInt("ok", lastOk); }
      setMsg("updated %d list%s%s%s", nNew, nNew == 1 ? "" : "s", nFail ? ", others failed (kept)" : "", plainCount ? " (plain HTTP: no RAM for HTTPS)" : "");
      pending = true;
    } else setMsg("could not save the new lists, keeping the current ones");
  }
  Serial.printf("[hostdb] %s\n", msg);
  for (int s = 0; s < NSETS; s++) free(newTxt[s]);
  free(oldPay); pf.end();
  busy = false;
  vTaskDelete(nullptr);
}

// ── public ──
bool startUpdate() {
  if (busy || !part || !wifimgr::connected()) return false;
  busy = true; setMsg("starting");
  if (xTaskCreatePinnedToCore(updTask, "hostdb", 14336, nullptr, 1, nullptr, 0) != pdPASS) { busy = false; setMsg("no memory for the update"); return false; }
  return true;
}

void begin() {
  part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x41, "hosts");
  Preferences pf; pf.begin("hostdb", true); lastOk = pf.getUInt("ok", 0); lastTry = pf.getUInt("try", 0); pf.end();
  if (!part) { Serial.println("[hostdb] no hosts partition: built-in lists only"); return; }
  loadFlash();
  setMsg("%s", tabs[XRF].arr || tabs[YSF].arr || tabs[P25].arr ? "downloaded lists in use" : "built-in lists");
}

void service(uint32_t now) {
  if (pending) { pending = false; loadFlash(); }
  static uint32_t chk = 0;
  if (busy || now < 120000 || now - chk < 60000) return;
  chk = now;
  if (!part || !wifimgr::connected()) return;
  const time_t t = time(nullptr); if (t < 1700000000) return;           // clock not set yet
  if ((uint32_t)t - lastOk < WEEK_S || (uint32_t)t - lastTry < DAY_S) return;
  const mmdvm::Info& mi = mmdvm::info();
  if (mi.heardCount && now - mi.heard[0].ms < 60000) return;            // flash writes stall the modem for a moment: wait for a quiet minute
  Serial.println("[hostdb] weekly update"); startUpdate();
}

void selfTest() {
  Serial.printf("[hostdb] %s\n", statusJson().c_str());
  int n; const DvHost* x = dv(NXDN, n); bool f = false;
  for (int i = 0; i < n; i++) if (!strcmp(x[i].id, "31313")) { f = true; Serial.printf("[hostdb] NXDN 31313 -> %s:%u\n", x[i].host, x[i].port); }
  if (!f) Serial.println("[hostdb] NXDN 31313 NOT FOUND");
  x = dv(P25, n); Serial.printf("[hostdb] P25: %d entries, first %s, last %s\n", n, n ? x[0].id : "-", n ? x[n - 1].id : "-");
  const YsfHost* y = ysf(n); const char* sorted = "ok"; for (int i = 1; i < n; i++) if (y[i].id <= y[i - 1].id) sorted = "BAD";
  Serial.printf("[hostdb] YSF: %d entries, sorted %s\n", n, sorted);
  const char* bad[] = { "XRF000\t1.2.3.4\nXRF001\t1.2.3.5\n", "<html>Just a moment...</html>\nfoo bar\nbaz\n" };   // a short list, and a web page instead of a list
  for (int k = 0; k < 2; k++) for (int s = 0; s < NSETS; s += 3) {
    char* b = strdup(bad[k]); Tab t; int bd = 0, tot = 0; const bool pr = parseSet(s, b, t, bd, tot);
    Serial.printf("[hostdb] made-up bad data %d as %s list: %s\n", k, LABEL[s], pr && acceptable(s, t, bd, tot) ? "ACCEPTED (wrong)" : "rejected (ok)");
    if (t.arr) free(t.arr); free(b);
  }
  Serial.printf("[hostdb] heap free %u, largest %u, PSRAM free %u\n", (unsigned)ESP.getFreeHeap(), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL), (unsigned)ESP.getFreePsram());
}

void shortStatus(char* out, size_t n) {
  if (busy) { snprintf(out, n, "Lists: downloading..."); return; }
  const time_t t = time(nullptr);
  if (!lastOk) { snprintf(out, n, "Lists: built-in%s", lastTry ? " (last try failed)" : ""); return; }
  if (t < 1700000000) { snprintf(out, n, "Lists: downloaded"); return; }
  const long age = (long)((uint32_t)t - lastOk);
  if (age < 3600) snprintf(out, n, "Lists: updated just now");
  else if (age < 2 * 86400L) snprintf(out, n, "Lists: updated %ld h ago", age / 3600);
  else snprintf(out, n, "Lists: updated %ld days ago", age / 86400L);
}

String statusJson() {
  String o = "{\"busy\":"; o += busy ? "true" : "false"; o += ",\"msg\":\""; o += msg; o += "\",\"ok\":"; o += lastOk; o += ",\"try\":"; o += lastTry;
  o += ",\"src\":\"pistar.uk host files (reflector data: DVRef)\",\"sets\":[";
  for (int s = 0; s < NSETS; s++) {
    if (s) o += ",";
    const int n = tabs[s].arr ? tabs[s].n : builtinCount(s);
    o += "{\"l\":\""; o += LABEL[s]; o += "\",\"n\":"; o += n; o += ",\"b\":"; o += builtinCount(s); o += ",\"d\":"; o += tabs[s].arr ? "1" : "0"; o += "}";
  }
  return o + "]}";
}

}  // namespace hostdb
