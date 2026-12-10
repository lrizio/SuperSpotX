// Receive offset calibration: with the radio transmitting, try a range of modem frequency offsets, count the frames that pass their
// error check at each one, and pick the middle of the good range. All modes: D-STAR, YSF, DMR, P25, NXDN and M17.
// While it runs, radio frames are only counted (nothing goes to the reflector) and no reflector call is transmitted.
#pragma once
#include <Arduino.h>

namespace calib {

enum class State : uint8_t { IDLE, COARSE, FINE, DONE, FAILED };

// requests from the screen; carried out by service() on the main loop
void requestStart();
void requestSave();            // keep the result (saved for the mode)
void requestCancel();          // stop, and put the previous offset back

void service(uint32_t now);
void frame(bool good);         // from the codec: one radio frame was received, and whether it passed its check
void ysfFrame(const uint8_t* f120);   // a YSF radio frame: checked here
void dmrFrame(const uint8_t* f34);    // a DMR radio burst (control byte, then 33 bytes): checked here
void dstarFrame(const uint8_t* ambe9);   // a D-STAR voice frame: checked here
void m17Frame(const uint8_t* lich12);    // an M17 stream frame, the 12 coded LICH bytes (after decorrelating and de-interleaving): checked here
bool active();                 // a sweep is running

State state();
bool supported();              // the current mode can be calibrated
int  progress();               // 0..100
long offsetNow();              // the offset being tried (Hz)
long result();                 // DONE: the chosen offset
long previous();               // the offset before calibration
int  stepGood();               // good / all frames of the step being measured
int  stepAll();
const char* failure();         // FAILED: why

}  // namespace calib
