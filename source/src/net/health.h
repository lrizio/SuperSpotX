// Connection health: is there really internet behind the Wi-Fi (or a hotel sign-in page), how fast and how lossy is the path, and how far
// is the reflector / network the unit is linked to. A background task measures every ~30 s: ICMP bursts (3 pings) to the Wi-Fi gateway,
// to an internet anchor (1.1.1.1) and to the linked reflector or network host, and an HTTP "generate_204" check that tells a hotel
// captive portal apart from real internet. The Wi-Fi manager uses the result to move to another saved network when the current one has no internet.
#pragma once
#include <Arduino.h>
#include <IPAddress.h>

namespace health {

enum class Net : uint8_t { UNKNOWN, OFFLINE, OK, CAPTIVE, NONE };
struct Probe { int rttMs = -1; int lossPct = -1; uint32_t at = 0; };      // rtt -1 = no reply; loss -1 = not measured yet

void begin();
void service(uint32_t now);                 // main loop: hands the current reflector / network host to the task, passes the verdict to the Wi-Fi manager

Net internet();
const char* internetName();                 // "unknown", "offline", "ok", "captive portal", "no internet"
const Probe& gateway();
const Probe& anchor();                      // internet anchor
const Probe& host();                        // linked reflector / network
const char* hostName();                     // what host() measures, "" if nothing is linked
int quality();                              // 0 unknown, 1 good, 2 fair, 3 poor (from the anchor, or the host when that is slower)
void checkNow();                            // run a measurement round now

}  // namespace health
