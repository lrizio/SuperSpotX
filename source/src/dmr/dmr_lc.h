// DMR embedded link-control (LC) decoder: who is calling (source ID) and to whom (talkgroup / private ID).
// The MMDVM_HS DMO modem hands over voice bursts B..F as frames of 34 bytes (control byte 1..5 + a 33-byte burst); bursts B..E of every
// superframe carry the 128-bit embedded LC (4 x 32 bits in the centre of the burst). Layout, verified against a real transmission
// (the checksum and all 16 column / 7 row parities pass; TG 5):
//   raw = frag1 | frag2 | frag3 | frag4 (MSB first); matrix M[r][c] = raw[8*c + r], 8 rows x 16 columns
//   row 7 = column parity, every row has even parity (extended Hamming 16,11,4), the 5-bit checksum sits in column 10 of rows 2..6,
//   the 72 LC bits are the other cells of rows 0..6 x columns 0..10 in row-major order:
//   FLCO(8: PF,R,6-bit FLCO) FID(8) service options(8) destination(24) source(24); checksum = sum of the 9 bytes modulo 31.
#pragma once
#include <Arduino.h>

namespace dmrlc {

struct Lc { bool group; uint8_t flco, fid, opts; uint32_t dst, src; };

void reset();                                   // a new transmission starts
bool feed(const uint8_t* f34, Lc& out);         // one modem DMR frame; true when a new valid LC has just been decoded
bool selfTest();                                // decode a real captured superframe and print PASS/FAIL on the serial console

}  // namespace dmrlc
