// Profiles: a whole station set-up in one tap - mode, frequency, power and the reflector (or DMR network) to link - up to 8, kept in flash.
// A profile can be bound to a Wi-Fi network: when the unit joins that network the profile is applied by itself (home, hotel, phone hotspot).
#pragma once
#include <Arduino.h>

namespace profiles {

static const int MAX = 8;
struct Profile { char name[14]; uint8_t mode; uint32_t hz; uint8_t pwr; char link[48]; char ssid[33]; };
// link: "" nothing, "REF030C" / "XRF757D" / "DCS001B" (D-STAR), "Y00820" / "F00101" (YSF / FCS), "NET" (DMR network),
// "5057" or "TG@host:port" (P25 / NXDN), "M17-VK7 C" (M17)

void begin();
int count();
const Profile& get(int i);
bool save(const Profile& p);              // new, or replaces the one with the same name; false if full / bad name
bool remove(int i);
bool bind(int i, const char* ssid);       // "" clears; a network belongs to one profile only
int  forSsid(const char* ssid);           // index of the profile bound to that network, -1 if none

}  // namespace profiles
