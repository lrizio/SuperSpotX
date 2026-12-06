// Reflector host tables that update themselves. The firmware carries built-in tables (the *_hosts.h files); once a week, or on the
// System tab's button, a background task downloads the Pi-Star host files (https://www.pistar.uk/downloads/*_Hosts.txt, reflector
// data from DVRef), checks them, and stores the good ones in the "hosts" flash partition (two slots, written alternately, so a
// failed or interrupted download never damages the lists in use). At boot the stored lists replace the built-in ones; any list that
// is missing or fails its checks keeps using the built-in table.
#pragma once
#include <Arduino.h>
#include "hostdb_types.h"

namespace hostdb {

enum Set : int { XRF = 0, DCS, REF, YSF, P25, NXDN, M17, NSETS };

void begin();                      // load the stored lists (flash -> PSRAM); call before the links start
void service(uint32_t now);        // from loop(): weekly schedule, and applies a finished download
bool startUpdate();                // the button: false if a download is already running or there is no Wi-Fi

const DextraHost* dextra(Set s, int& n);   // XRF / DCS / REF
const YsfHost*    ysf(int& n);             // sorted by id
const DvHost*     dv(Set s, int& n);       // P25 / NXDN (sorted by number), M17 (sorted by name)

void selfTest();                   // serial "J": counts, lookups, rejection checks on made-up bad data, memory
void shortStatus(char* out, size_t n);   // one line for the touch screen: "downloading...", "updated 2 days ago", ...
String statusJson();               // {"busy":..,"msg":"..","ok":epoch,"try":epoch,"src":"..","sets":[{"n":..,"b":..,"d":0|1},..]}

}  // namespace hostdb
