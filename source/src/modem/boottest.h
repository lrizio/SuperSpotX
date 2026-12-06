// The modem's STM32 ROM bootloader, entered with BOOT0 + reset; the modem is restarted normally afterwards. All of these
// block the main loop. run() and dump() only read; flashImage() erases and rewrites the modem's flash.
#pragma once
#include <Arduino.h>

namespace boottest {
void run();       // serial 'Q': chip ID and read protection (read-only)
void dump();      // serial 'R': read the whole modem flash and send it to the PC as hex (read-only)
const char* checkImage(const uint8_t* d, uint32_t len);   // nullptr = suits this modem, else why not
bool flashImage(const uint8_t* d, uint32_t len);          // check, erase, write, verify
void receive(const char* args);                           // serial 'G <size> <crc32> CHECK|FLASH'
}
