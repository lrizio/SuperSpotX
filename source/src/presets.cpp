#include "presets.h"
#include <Preferences.h>
#include "config.h"
#include "logtee.h"            // LAST include: from here on Serial is the logging tee (browser log viewer)

namespace presets {

static Preferences prefs;
static Preset list[MAX];
static int n = 0;

static void persist() {
  prefs.putUChar("n", (uint8_t)n);
  for (int i = 0; i < n; i++) {
    char k[8];
    snprintf(k, sizeof k, "m%d", i); prefs.putString(k, list[i].name);
    snprintf(k, sizeof k, "h%d", i); prefs.putUInt(k, list[i].hz);
    snprintf(k, sizeof k, "p%d", i); prefs.putUChar(k, list[i].pwr);
  }
}

void begin() {
  prefs.begin("presets", false);
  if (!prefs.isKey("n")) {                              // first start
    strlcpy(list[0].name, "Home", sizeof list[0].name); list[0].hz = RF_RX_HZ; list[0].pwr = RF_POWER_PCT; n = 1; persist();
    return;
  }
  n = prefs.getUChar("n", 0); if (n > MAX) n = 0;
  for (int i = 0; i < n; i++) {
    char k[8];
    snprintf(k, sizeof k, "m%d", i); prefs.getString(k, list[i].name, sizeof list[i].name);
    snprintf(k, sizeof k, "h%d", i); list[i].hz = prefs.getUInt(k, RF_RX_HZ);
    snprintf(k, sizeof k, "p%d", i); list[i].pwr = prefs.getUChar(k, RF_POWER_PCT);
  }
}

int count() { return n; }
const Preset& get(int i) { return list[(i >= 0 && i < n) ? i : 0]; }

bool save(const char* name, uint32_t hz, uint8_t pwr) {
  char nm[14]; int k = 0;
  for (const char* p = name; *p && k < 12; p++) if (isalnum((unsigned char)*p) || *p == ' ' || *p == '-' || *p == '_' || *p == '.') nm[k++] = *p;
  while (k > 0 && nm[k - 1] == ' ') k--;
  nm[k] = 0;
  if (!nm[0] || hz < 100000000UL || hz > 999999999UL || pwr < 1 || pwr > 100) return false;
  int at = -1; for (int i = 0; i < n; i++) if (!strcasecmp(list[i].name, nm)) at = i;
  if (at < 0) { if (n >= MAX) return false; at = n++; }
  strlcpy(list[at].name, nm, sizeof list[at].name); list[at].hz = hz; list[at].pwr = pwr;
  persist();
  Serial.printf("[presets] saved '%s' %lu Hz %u%%\n", nm, (unsigned long)hz, pwr);
  return true;
}

bool remove(int i) {
  if (i < 0 || i >= n || n <= 1) return false;          // keep at least one
  for (int j = i; j < n - 1; j++) list[j] = list[j + 1];
  n--; persist();
  return true;
}

}  // namespace presets
