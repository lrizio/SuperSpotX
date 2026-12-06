// DMR ID -> callsign lookup. The table lives in its own flash partition ("dmrdb", built by tools/build_dmrdb.py from DMRIds.dat),
// memory-mapped and binary searched, so a lookup costs about 18 reads and no RAM.
#pragma once
#include <Arduino.h>
namespace dmrdb {
bool begin();                            // map the partition; false if it is missing or empty
uint32_t count();
bool lookup(uint32_t id, char* call, size_t len);   // callsign (max 8 chars) -> true if found
}
