#pragma once
/* Copy this file to secrets.h (git-ignored) and fill in your networks. These are only the FIRST-BOOT seed:
   after that, networks are stored in flash and managed from the touch screen (WiFi page). */

struct WifiCred { const char* ssid; const char* pass; };
const WifiCred WIFI_NETWORKS[] = {
  { "your-wifi-ssid", "your-wifi-password" },
};
const int N_NETS = sizeof(WIFI_NETWORKS) / sizeof(WIFI_NETWORKS[0]);
