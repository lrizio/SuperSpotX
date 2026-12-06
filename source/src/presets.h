// Frequency presets: a name, a frequency and a transmit power, up to 8, kept in flash. Used when the unit moves between places (a quiet
// channel in a new city, higher power in the car, low power in a hotel room).
#pragma once
#include <Arduino.h>

namespace presets {

static const int MAX = 8;
struct Preset { char name[14]; uint32_t hz; uint8_t pwr; };

void begin();                                        // load; the first start creates "Home" from the config.h defaults
int count();
const Preset& get(int i);
bool save(const char* name, uint32_t hz, uint8_t pwr);   // a new preset, or the one with the same name replaced; false if full / bad name
bool remove(int i);

}  // namespace presets
