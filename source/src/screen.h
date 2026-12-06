// Screen brightness: a day level, a dim level used after a period without touching the screen, and a night level that stays until switched
// off (a dark car or hotel room). The backlight is PWM-driven; the levels are percentages, perceived-brightness corrected.
#pragma once
#include <Arduino.h>

namespace screen {

void begin();                          // load the saved levels
void service(uint32_t now);            // main loop: picks the level (night / idle-dim / day) and sets the backlight

int  day();                            // 1..100
int  dim();
int  night();
int  idleS();                          // seconds without a touch before dimming; 0 = never
bool nightOn();
void setDay(int pct);
void setDim(int pct);
void setNight(int pct);
void setIdleS(int seconds);
void setNightOn(bool on);
bool alertOn();                        // wake the screen when a call arrives
void setAlertOn(bool on);
void alert(uint32_t now);              // a call has arrived: show it at once, even if dimmed or in night mode
int  nextIdle(int current);            // Off -> 30 s -> 1 min -> 5 min -> 10 min -> Off (for a cycling button)

}  // namespace screen
