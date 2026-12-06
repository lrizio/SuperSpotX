#pragma once
#include "IPAddress.h"
struct WiFiShim { bool hostByName(const char*, IPAddress&) { return false; } };
static WiFiShim WiFi;
