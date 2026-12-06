// D-STAR echo test (UR = "       E"): record the received transmission, then replay it on RF.
// Also REPLAY from the screen. Transmit is DISARMED at every boot; arm by tapping the header bar (serial 't').
// Safety: only transmits when armed; auto-disarms after 10 min; the header CRC code must have matched a real received header
// before any transmit; a transmission is capped at 20 s; only echo/replay replies are ever sent.
#pragma once
#include <Arduino.h>

namespace echo {

void onHeader(const uint8_t* hdr41);   // called by the modem driver for each RX header / voice frame / end
void onData(const uint8_t* d12);
void onEot();
void onLost();
void service(uint32_t now);            // state machine; call every loop

void debugPrint();                     // one status line on the USB serial (serial command 's')
void arm(bool on);
bool armed();
bool replayLast();                     // schedule a replay of the last recorded transmission (needs armed)
bool busy();                           // waiting for or doing a transmission
int  txSent();
int  txTotal();
int  recorded();                       // voice frames stored from the last transmission
int  crcState();                       // 0 not verified yet, 1 header CRC matched, -1 mismatch
uint32_t armRemainingS();
const char* stateName();

}  // namespace echo
