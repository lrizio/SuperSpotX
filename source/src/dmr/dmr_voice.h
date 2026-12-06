// Two-way DMR audio between the radio (simplex MMDVM hat) and the DMR network. The AMBE voice is passed through untouched; only the sync /
// signalling fields are rewritten. Half duplex: whichever side starts talking first owns the channel until its call ends.
//   radio -> network: only calls whose source ID is the owner's (DMR_OWN_ID) are forwarded. Frames are held until the caller is known.
//   network -> radio: one call (stream) at a time; group calls, and private calls addressed to the owner.
#pragma once
#include <Arduino.h>
#include "dmr_lc.h"

namespace dmrvoice {

void onRfFrame(const uint8_t* f34);          // one DMR frame from the modem (control byte + 33-byte burst)
void onRfLc(const dmrlc::Lc& lc);            // the caller was decoded from the embedded LC of the current radio call
void onRfLost();
void onNetPacket(const uint8_t* dmrd);       // a DMRD packet from the master (at least 53 bytes)
void service(uint32_t now);                  // call every loop
const char* lastTxNote();                    // why the latest call was not passed on ("" = nothing to report)
bool sendingToRadio();

}  // namespace dmrvoice
