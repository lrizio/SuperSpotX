#include "calllog.h"
#include <esp_partition.h>
#include "logtee.h"            // LAST include: from here on Serial is the logging tee (browser log viewer)

namespace calllog {

static const esp_partition_t* part = nullptr;
static uint32_t base = 0;                              // start of the log area inside the partition
static const uint32_t AREA = 0x20000, SECTOR = 4096;
static const int PER_SECTOR = SECTOR / sizeof(Rec);    // 64
static const int SLOTS = (AREA / SECTOR - 1) * PER_SECTOR;
static int next = 0, stored = 0;
static uint32_t seq = 1;
static const char MAGIC[8] = { 'S', 'S', 'L', 'O', 'G', '0', '0', '1' };

static uint32_t slotOff(int i) { return base + SECTOR + (uint32_t)i * sizeof(Rec); }

static void format() {
  esp_partition_erase_range(part, base, AREA);
  esp_partition_write(part, base, MAGIC, sizeof MAGIC);
  next = 0; stored = 0; seq = 1;
}

void begin() {
  part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, "dmrdb");
  if (!part || part->size < AREA + 0x100000) { part = nullptr; Serial.println("[calllog] no storage"); return; }
  base = part->size - AREA;
  char h[8];
  if (esp_partition_read(part, base, h, sizeof h) != ESP_OK || memcmp(h, MAGIC, sizeof MAGIC) != 0) { Serial.println("[calllog] first use: preparing storage"); format(); return; }
  uint32_t best = 0; int bestIdx = -1; stored = 0;
  for (int i = 0; i < SLOTS; i++) {
    Rec r; if (esp_partition_read(part, slotOff(i), &r, sizeof r) != ESP_OK) break;
    if (r.magic != 0xA5 || r.seq == 0xFFFFFFFFu) continue;
    stored++;
    if (bestIdx < 0 || r.seq > best) { best = r.seq; bestIdx = i; }
  }
  if (bestIdx >= 0) { next = (bestIdx + 1) % SLOTS; seq = best + 1; }
  Serial.printf("[calllog] %d calls stored\n", stored);
}

static void clean(char* d, const char* s, size_t n) { size_t k = 0; for (; s[k] && k + 1 < n; k++) d[k] = (s[k] >= 0x20 && s[k] < 0x7F && s[k] != '"' && s[k] != '\\') ? s[k] : '_'; d[k] = 0; }

void add(const mmdvm::Heard& h, uint32_t epoch) {
  if (!part) return;
  Rec r; memset(&r, 0, sizeof r);
  r.magic = 0xA5; r.mode = h.mode; r.src = h.isRf() ? 0 : (h.src[0] == 'N' ? 2 : 1);
  r.rssi = h.rssi ? (int8_t)mmdvm::rssiDbm(h.rssi) : 0;
  r.seq = seq; r.epoch = epoch; r.frames = h.frames;
  clean(r.call, h.my, sizeof r.call); clean(r.sfx, h.sfx, sizeof r.sfx);
  const char* to = h.ur;
  if (strlen(to) >= sizeof r.to && (!strncmp(to, "ID ", 3) || !strncmp(to, "TG ", 3))) { r.src |= to[0] == 'I' ? TO_ID : TO_TG; to += 3; }
  clean(r.to, to, sizeof r.to);
  clean(r.via, h.isRf() ? h.rpt1 : h.via, sizeof r.via);
  if ((next % PER_SECTOR) == 0) esp_partition_erase_range(part, slotOff(next), SECTOR);       // a new sector: wipe it (the oldest calls go)
  if (esp_partition_write(part, slotOff(next), &r, sizeof r) != ESP_OK) return;
  next = (next + 1) % SLOTS; seq++;
  if (stored < SLOTS - PER_SECTOR) stored++;
  else stored = SLOTS - PER_SECTOR + ((next % PER_SECTOR) ? (next % PER_SECTOR) : PER_SECTOR);   // once full, each wiped sector costs up to 64 old entries
}

int count() { return stored; }
uint32_t revision() { return seq; }

void toText(const Rec& r, char* out, size_t n) {
  snprintf(out, n, "%s%.8s", (r.src & TO_ID) ? "ID " : (r.src & TO_TG) ? "TG " : "", r.to);
}

void each(int limit, void (*fn)(const Rec&, void*), void* ctx) {
  if (!part) return;
  int i = next, shown = 0;
  for (int k = 0; k < SLOTS && shown < limit; k++) {
    i = (i + SLOTS - 1) % SLOTS;
    Rec r; if (esp_partition_read(part, slotOff(i), &r, sizeof r) != ESP_OK) break;
    if (r.magic != 0xA5 || r.seq == 0xFFFFFFFFu) break;                 // reached the oldest (or an erased sector)
    fn(r, ctx); shown++;
  }
}

void clear() { if (part) { format(); Serial.println("[calllog] cleared"); } }

}  // namespace calllog
