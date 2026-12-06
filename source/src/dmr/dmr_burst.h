// DMR burst coding (ETSI TS 102 361-1): the parts of a 33-byte burst the hotspot has to write itself. Plain C++ (no Arduino), so it is
// unit-tested on the PC (tools/test_dmr_burst.cpp).
//  * sync words: a simplex hotspot talks to the radio with the "mobile sourced" syncs (the network usually carries "base sourced" ones)
//  * EMB (voice bursts B..F): colour code + LCSS, protected by QR(16,7,6)
//  * slot type (data bursts): colour code + data type, protected by Golay(20,8,7)
//  * full link control bursts (voice LC header / terminator): RS(12,9) + BPTC(196,96), used when our radio's own header/terminator was missed
#pragma once
#include <stdint.h>

namespace dmrburst {

enum : uint8_t { DT_VOICE_LC_HEADER = 1, DT_TERMINATOR = 2 };

void setVoiceSync(uint8_t* b33);                                  // burst A
void setDataSync(uint8_t* b33);                                   // header / terminator / data
void setEmb(uint8_t* b33, uint8_t cc, uint8_t voiceN);            // voice bursts B..F (voiceN 1..5); the embedded LC bits are kept
void setSlotType(uint8_t* b33, uint8_t cc, uint8_t dataType);
uint16_t embWord(uint8_t cc, uint8_t lcss);                       // the 16-bit EMB word
uint32_t slotTypeWord(uint8_t cc, uint8_t dataType);              // the 20-bit slot type word

void silenceVoice(uint8_t* b33);                                  // three silent AMBE frames (sync/EMB field still to be set)
void buildFullLc(uint8_t* b33, uint8_t cc, uint8_t dataType, bool group, uint32_t dst, uint32_t src, uint8_t fid, uint8_t opts);
bool parseFullLc(const uint8_t* b33, uint8_t dataType, bool& group, uint32_t& dst, uint32_t& src, uint8_t& fid, uint8_t& opts);   // false if RS check fails (no error correction)

}  // namespace dmrburst
