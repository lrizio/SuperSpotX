// SuperSpot touch UI (LVGL 9, 480x272): status bar, four pages (HOME, HEARD, RADIO, WIFI) and a password keyboard overlay.
// Buttons never call the modem/Wi-Fi code directly (LVGL runs in its own task): they post a Command that the main loop executes.
#pragma once
#include <Arduino.h>

namespace ui {

enum class Cmd : uint8_t { NONE, MODEM_CONFIG, MODEM_RESET, REPLAY, MODE_SET, ARM_TOGGLE, CLEAR_COUNTERS,
                           WIFI_SCAN, WIFI_CONNECT_SAVED, WIFI_CONNECT_NEW, WIFI_FORGET, NET_TOGGLE,
                           REF_SELECT_TEXT, REF_PICK, REF_MODULE, REF_LINK, REF_PROTO, SET_FREQ, WIFI_AP,
                           PRESET_USE, PRESET_SAVE, PRESET_DEL, POWER_DELTA,
                           SCREEN_DAY_DELTA, SCREEN_NIGHT, SCREEN_IDLE,
                           PROFILE_USE, PROFILE_SAVE, PROFILE_DEL, PROFILE_BIND,
                           HEARD_LINK, SCREEN_ALERT, HOSTS_UPDATE };
struct Command { Cmd cmd; char a[48]; char b[65]; };       // a = SSID, b = password (WIFI_CONNECT_NEW)

void init();                          // build all screens (call once, after displayInit())
void update(uint32_t now);            // refresh dynamic content from the modem / echo / Wi-Fi state (main loop; takes the display lock)
bool nextCommand(Command& c);         // main loop: pop one pending UI command
void showPage(int i);                 // 0 HOME, 1 HEARD, 2 RADIO, 3 WIFI, 4 LINK
void setBootInfo(const char* resetReason, uint32_t bootCount);    // shown on the RADIO page (why the board last restarted)
int  currentPage();

}  // namespace ui
