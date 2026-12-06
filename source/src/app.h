// Small bridge from the web UI to the application logic that lives in main.cpp.
#pragma once
#include <Arduino.h>
void appSetMode(int sel);          // 1 D-STAR, 2 YSF, 3 DMR (saved, modem reconfigured)
int  appModeSel();
void appSetOffset(long hz);        // modem frequency offset, RX and TX (saved)
bool appSetFrequencyMHz(double mhz);   // simplex RX = TX frequency, any value the modem accepts; saved once the modem has taken it
uint32_t appFrequencyHz();             // nominal frequency (without the crystal correction)
const char* appFreqMessage();          // result of the last change ("" if none)
bool appSetPowerPct(int pct);           // transmit power in percent (1-100), saved; the modem is reconfigured
int  appPowerPct();
bool appCaptureProfile(const char* name, bool bindNet);   // save the current mode / frequency / power / link as a profile
bool appApplyProfile(int i);
bool appLinkVia(int mode, const char* via);   // link the reflector a heard call came from (mode 1 D-STAR "REF030 C", 2 YSF "00006 NAME" / "FCS001-01")
bool appApplyPreset(int i);             // frequency + power of a saved preset
bool appButtonTextDark();           // button text colour: false = white (default), true = dark on lighter buttons
void appSetButtonText(bool dark);       // saved; the unit restarts to rebuild the screen styles
const char* appResetReason();
uint32_t appBootCount();
