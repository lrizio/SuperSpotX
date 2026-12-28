#pragma once
// Device name (v0.25): the name you give this hotspot on the web page. It is saved in flash (namespace "devname"),
// shown on the monitors via /m5status.php ("name") and, lower-cased with dashes, used as the network host name (mDNS + DHCP).
#include <Arduino.h>
#include <Preferences.h>
#include "config.h"
namespace devname {
inline String display(const char* def) { Preferences p; p.begin("devname", false); String s = p.getString("name", def); p.end(); return s; }
inline String host(const char* def) {
  String s = display(def), o;
  for (size_t i = 0; i < s.length() && o.length() < 30; i++) {
    char c = tolower((unsigned char)s[i]);
    if (isalnum((unsigned char)c)) o += c;
    else if (o.length() && o[o.length() - 1] != '-') o += '-';
  }
  while (o.length() && o[o.length() - 1] == '-') o.remove(o.length() - 1);
  return o.length() ? o : String(def);
}
inline void save(const String& name) { Preferences p; p.begin("devname", false); p.putString("name", name); p.end(); }
inline String label() { Preferences p; p.begin("devname", false); String s = p.getString("label", ""); p.end(); return s; }
inline void saveLabel(const String& t) { Preferences p; p.begin("devname", false); p.putString("label", t); p.end(); }
inline int essid() {   // DMR ESSID (last two digits of the DMR login ID): saved value, else derived from this unit's MAC so no two boxes share an ID
  Preferences p; p.begin("devname", false); int v = p.getInt("essid", -1); p.end();
  if (v >= 0 && v <= 99) return v;
  const uint64_t m = ESP.getEfuseMac();
  return 10 + (int)(((m & 0xFF) + ((m >> 8) & 0xFF) * 7 + ((m >> 16) & 0xFF) * 31 + ((m >> 24) & 0xFF) * 3 + ((m >> 32) & 0xFF) * 13 + ((m >> 40) & 0xFF) * 17) % 90);
}
inline uint32_t dmrId() { Preferences p; p.begin("devname", false); uint32_t v = p.getUInt("dmrid", 0); p.end(); return v; }   // your own DMR ID (6-7 digits) set on the web page; 0 = use the one compiled into dmr_secrets.h
inline void saveDmrId(uint32_t v) { Preferences p; p.begin("devname", false); p.putUInt("dmrid", v); p.end(); }
inline uint32_t ownId() { uint32_t v = dmrId(); return v ? v : (uint32_t)DMR_OWN_ID; }   // the owner's DMR ID: set on the web page, else config.h
inline void saveEssid(int v) { Preferences p; p.begin("devname", false); p.putInt("essid", v); p.end(); }

// Station details (callsign, locator, position): set on the web page (System tab), saved in flash, so nothing personal is compiled in.
// The values in config.h are only the defaults used until you save your own. station() caches them; saveStation() refreshes the cache.
struct Station { char call[11]; char loc[7]; char place[21]; char country[20]; double lat, lon; };
inline Station& station() {
  static Station s; static bool loaded = false;
  if (!loaded) {
    Preferences p; p.begin("devname", false);
    strlcpy(s.call, p.getString("call", DMR_OWN_CALL).c_str(), sizeof s.call);
    strlcpy(s.loc, p.getString("loc", FCS_LOCATOR).c_str(), sizeof s.loc);
    strlcpy(s.place, p.getString("place", DMR_LOCATION).c_str(), sizeof s.place);
    strlcpy(s.country, p.getString("country", DMR_DESCRIPTION).c_str(), sizeof s.country);
    s.lat = p.getDouble("lat", DMR_LATITUDE); s.lon = p.getDouble("lon", DMR_LONGITUDE);
    p.end(); loaded = true;
  }
  return s;
}
inline const char* ownCall() { return station().call; }
inline bool callSet() { return strcmp(station().call, "N0CALL") != 0 && station().call[0]; }   // false until you save your own callsign
inline void saveStation(const String& call, const String& loc, double lat, double lon, const String& place, const String& country) {
  Preferences p; p.begin("devname", false);
  p.putString("call", call); p.putString("loc", loc); p.putString("place", place); p.putString("country", country);
  p.putDouble("lat", lat); p.putDouble("lon", lon); p.end();
  Station& s = station();
  strlcpy(s.call, call.c_str(), sizeof s.call); strlcpy(s.loc, loc.c_str(), sizeof s.loc);
  strlcpy(s.place, place.c_str(), sizeof s.place); strlcpy(s.country, country.c_str(), sizeof s.country); s.lat = lat; s.lon = lon;
}
}
