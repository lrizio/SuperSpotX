// Wi-Fi manager: several saved networks (flash), automatic connect to the strongest known one in range, failover,
// rescan when the link drops, and connect-on-demand to a new network (phone hotspot, another site). See DESIGN.md.
#pragma once
#include <Arduino.h>
#include <IPAddress.h>

namespace wifimgr {

struct ScanItem { char ssid[33]; int8_t rssi; bool open; bool saved; };

void begin();                       // load saved networks (first boot: seed from secrets.h) and start connecting
void service(uint32_t now);         // call every loop

bool connected();
int  rssi();                        // dBm, 0 when not connected
String ssid();                      // connected network name, "" when not connected
IPAddress ip();
const char* stateName();            // short state for the UI
int  retryInSec();                   // seconds until the next search attempt, -1 when not waiting
const char* lastMessage();          // human-readable status line ("connecting <SSID>...", "failed: wrong password?")

// Scan (asynchronous). Results are sorted strongest first, duplicates and hidden networks removed.
void startScan();
bool scanning();
int  scanCount();
const ScanItem& scanItem(int i);

// Saved networks, most recently used first (max 6).
int  savedCount();
const char* savedSsid(int i);
bool isSaved(const char* ssid);
bool forget(const char* ssid);

// Setup network: when no known network is reachable for a while (or when asked), the unit opens its own Wi-Fi network so a phone can join it
// and use the browser page to enter the hotel / phone-hotspot password. A captive-portal DNS sends every name to the unit.
bool apActive();
const char* apSsid();
const char* apPass();
IPAddress apIp();
int  apClients();
void apSet(bool on);
void reportInternet(bool ok, uint32_t badMs);   // from the health check: after about 75 s without real internet, move to another saved network in range
void apNewPass();                   // make a new setup-network password                // on by hand (stays on until switched off) / off

// Connect now. pass == nullptr uses the saved password; "" means an open network. Saved on success.
void connectTo(const char* ssid, const char* pass);

}  // namespace wifimgr
