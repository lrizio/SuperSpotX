#include "profiles.h"
#include <Preferences.h>
#include "logtee.h"            // LAST include: from here on Serial is the logging tee (browser log viewer)

namespace profiles {

static Preferences prefs;
static Profile list[MAX];
static int n = 0;

static void persist() {
  prefs.putUChar("n", (uint8_t)n);
  for (int i = 0; i < n; i++) {
    char k[8];
    snprintf(k, sizeof k, "n%d", i); prefs.putString(k, list[i].name);
    snprintf(k, sizeof k, "m%d", i); prefs.putUChar(k, list[i].mode);
    snprintf(k, sizeof k, "h%d", i); prefs.putUInt(k, list[i].hz);
    snprintf(k, sizeof k, "p%d", i); prefs.putUChar(k, list[i].pwr);
    snprintf(k, sizeof k, "l%d", i); prefs.putString(k, list[i].link);
    snprintf(k, sizeof k, "s%d", i); prefs.putString(k, list[i].ssid);
  }
}

void begin() {
  prefs.begin("profiles", false);
  n = prefs.getUChar("n", 0); if (n > MAX) n = 0;
  for (int i = 0; i < n; i++) {
    char k[8];
    snprintf(k, sizeof k, "n%d", i); prefs.getString(k, list[i].name, sizeof list[i].name);
    snprintf(k, sizeof k, "m%d", i); list[i].mode = prefs.getUChar(k, 1);
    snprintf(k, sizeof k, "h%d", i); list[i].hz = prefs.getUInt(k, 434800000UL);
    snprintf(k, sizeof k, "p%d", i); list[i].pwr = prefs.getUChar(k, 50);
    snprintf(k, sizeof k, "l%d", i); prefs.getString(k, list[i].link, sizeof list[i].link);
    snprintf(k, sizeof k, "s%d", i); prefs.getString(k, list[i].ssid, sizeof list[i].ssid);
  }
}

int count() { return n; }
const Profile& get(int i) { return list[(i >= 0 && i < n) ? i : 0]; }

bool save(const Profile& in) {
  Profile p = in; char nm[14]; int k = 0;
  for (const char* s = in.name; *s && k < 12; s++) if (isalnum((unsigned char)*s) || *s == ' ' || *s == '-' || *s == '_' || *s == '.') nm[k++] = *s;
  while (k > 0 && nm[k - 1] == ' ') k--;
  nm[k] = 0;
  if (!nm[0] || p.mode < 1 || p.mode > 6 || p.hz < 100000000UL || p.hz > 999999999UL || p.pwr < 1 || p.pwr > 100) return false;
  strlcpy(p.name, nm, sizeof p.name);
  int at = -1; for (int i = 0; i < n; i++) if (!strcasecmp(list[i].name, nm)) at = i;
  if (at < 0) { if (n >= MAX) return false; at = n++; }
  if (p.ssid[0]) for (int i = 0; i < n; i++) if (i != at && !strcmp(list[i].ssid, p.ssid)) list[i].ssid[0] = 0;
  list[at] = p;
  persist();
  Serial.printf("[profiles] saved '%s' mode %u %lu Hz %u%% link '%s' net '%s'\n", p.name, p.mode, (unsigned long)p.hz, p.pwr, p.link, p.ssid);
  return true;
}

bool remove(int i) {
  if (i < 0 || i >= n) return false;
  for (int j = i; j < n - 1; j++) list[j] = list[j + 1];
  n--; persist();
  return true;
}

bool bind(int i, const char* ssid) {
  if (i < 0 || i >= n) return false;
  if (ssid && ssid[0]) for (int j = 0; j < n; j++) if (j != i && !strcmp(list[j].ssid, ssid)) list[j].ssid[0] = 0;
  strlcpy(list[i].ssid, ssid ? ssid : "", sizeof list[i].ssid);
  persist();
  return true;
}

int forSsid(const char* ssid) {
  if (!ssid || !ssid[0]) return -1;
  for (int i = 0; i < n; i++) if (!strcmp(list[i].ssid, ssid)) return i;
  return -1;
}

}  // namespace profiles
