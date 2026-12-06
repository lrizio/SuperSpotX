#include "dmr_db.h"
#include <esp_partition.h>
#include "logtee.h"            // LAST include: from here on Serial is the logging tee (browser log viewer)
namespace dmrdb {
static const uint8_t* base = nullptr;
static uint32_t n = 0;
bool begin() {
  const esp_partition_t* p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, "dmrdb");
  if (!p) { Serial.println("[dmrdb] partition missing"); return false; }
  const void* m; esp_partition_mmap_handle_t h;
  if (esp_partition_mmap(p, 0, p->size, ESP_PARTITION_MMAP_DATA, &m, &h) != ESP_OK) { Serial.println("[dmrdb] mmap failed"); return false; }
  const uint8_t* b = (const uint8_t*)m;
  if (memcmp(b, "DMRDB1", 6) != 0) { Serial.println("[dmrdb] no table flashed"); return false; }
  uint32_t c; memcpy(&c, b + 8, 4);
  if (16 + 12ULL * c > p->size) return false;
  base = b; n = c;
  Serial.printf("[dmrdb] %lu IDs\n", (unsigned long)n);
  return true;
}
uint32_t count() { return n; }
bool lookup(uint32_t id, char* call, size_t len) {
  if (!base || !len) return false;
  int32_t lo = 0, hi = (int32_t)n - 1;
  while (lo <= hi) {
    int32_t mid = (lo + hi) / 2; const uint8_t* r = base + 16 + 12 * (size_t)mid;
    uint32_t v; memcpy(&v, r, 4);
    if (v == id) { size_t k = 0; while (k < 8 && r[4 + k] && k + 1 < len) { call[k] = (char)r[4 + k]; k++; } call[k] = 0; return true; }
    if (v < id) lo = mid + 1; else hi = mid - 1;
  }
  return false;
}
}
