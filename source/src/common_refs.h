// The short "common reflectors" list of each mode, shown by the COMMON button (touch LINK page) and on the web Link page.
// Edit here, then rebuild; both screens read this table. Up to 8 per mode (the touch panel has 8 places); keep labels short.
// "code" is what the pick command of that mode takes (the same text as a recent entry):
//   D-STAR "REF030 C" (name + module), YSF "Y" + 5 digit id, DMR / P25 / NXDN the talkgroup number, M17 "M17-VK7 A".
// Apart from DMR, every entry must be in that mode's built-in host table.
#pragma once

namespace refs {

struct Common { const char* code; const char* label; };

static const Common DSTAR[] = {
  {"REF001 C", "REF001 C  worldwide"},
  {"REF030 C", "REF030 C  busy, US"},
  {"REF023 B", "REF023 B  Australia"},
  {"REF023 C", "REF023 C  Australia"},
  {"XRF757 D", "XRF757 D"},
};
static const Common YSF[] = {
  {"Y50505", "VK Calling  50505"},
  {"Y50500", "VK Nets  50500"},
  {"Y05055", "VK5 SA  05055"},
  {"Y32592", "America Link  32592"},
  {"Y00008", "WorldLink  00008"},
};
static const Common DMR[] = {
  {"505",  "TG 505  VK national"},
  {"3803", "TG 3803  VK3"},
  {"3809", "TG 3809  VK chat"},
};
static const Common P25[] = {
  {"10100", "10100  World Wide"},
  {"10200", "10200  North America"},
  {"10300", "10300  Europe"},
  {"50535", "50535  VK Multimode"},
  {"5057",  "5057  VK7 Tasmania"},
};
static const Common NXDN[] = {
  {"65000", "65000  World Wide"},
  {"10200", "10200  North America"},
  {"50525", "50525  DMR bridge"},
  {"50535", "50535  PrideNet"},
  {"5057",  "5057  VK7 Tasmania"},
  {"31313", "31313  Kansas City Wide"},
};
static const Common M17[] = {
  {"M17-VK7 A", "M17-VK7 A  Australia"},
  {"M17-M17 C", "M17-M17 C  main"},
  {"M17-USA A", "M17-USA A  USA"},
};

// mode: 1 D-STAR, 2 YSF, 3 DMR, 4 P25, 5 NXDN, 6 M17
inline const Common* list(int mode, int& n) {
#define REFS_LIST(a) do { n = (int)(sizeof(a) / sizeof(a[0])); return a; } while (0)
  switch (mode) {
    case 1: REFS_LIST(DSTAR);
    case 2: REFS_LIST(YSF);
    case 3: REFS_LIST(DMR);
    case 4: REFS_LIST(P25);
    case 5: REFS_LIST(NXDN);
    case 6: REFS_LIST(M17);
  }
#undef REFS_LIST
  n = 0; return nullptr;
}

}  // namespace refs
