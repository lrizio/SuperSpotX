// Waveshare ESP32-S3-Touch-LCD-5 (Rev 1.2): RGB panel via esp_lcd with IDF5 bounce buffers, CH422G IO expander (backlight, LCD and
// touch reset, TF card CS), GT911 touch, LVGL 9 glue. The same board is sold as 800x480 and 1024x600; LCD_W / LCD_H are set by
// displayInit() from the resolution stored in the GT911.
#pragma once
#include <Arduino.h>
#include <lvgl.h>

extern int LCD_W, LCD_H;             // valid after displayInit()
#define DISPLAY_GRAB_ROTATED 0

void displayInit();                  // expander, touch, panel, LVGL display + indev + tick + LVGL task
void displayLock();                  // LVGL is not thread safe: bracket every lv_* call made outside lv_timer callbacks
void displayUnlock();
void displayBacklight(bool on);
void displayBrightness(int pct);     // 1..100. The backlight is on/off only on this board: dimming is a black veil over the picture
uint32_t displayInactiveMs();        // time since the last touch
uint16_t* displayGrabFrame();        // copy of the frame being shown (RGB565, LCD_W*LCD_H); caller frees
void displayInjectTap(int x, int y, int ms = 150); // test aid: a press at screen coordinates, held for ms
bool displayTouchOk();
