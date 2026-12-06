// Row types of the reflector host tables (built-in tables in the *_hosts.h files, downloaded tables in hostdb.cpp).
#pragma once
#include <stdint.h>
struct DextraHost { const char* name; const char* ip; };
struct YsfHost { uint32_t id; const char* name; const char* ip; uint16_t port; };
struct DvHost { const char* id; const char* name; const char* host; uint16_t port; };
