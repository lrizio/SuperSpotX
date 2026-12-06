#pragma once
#include <deque>
#include <vector>
#include "IPAddress.h"
// a fake network: everything the firmware sends is kept in udpSent, and packets put in udpIn arrive from udpPeer
extern std::deque<std::vector<uint8_t>> udpSent, udpIn;
extern IPAddress udpPeer;
class WiFiUDP {
  std::vector<uint8_t> out, cur;
public:
  void begin(uint16_t) {}
  void stop() {}
  void beginPacket(IPAddress, uint16_t) { out.clear(); }
  void write(const uint8_t* p, size_t n) { out.insert(out.end(), p, p + n); }
  void endPacket() { udpSent.push_back(out); }
  int parsePacket() { if (udpIn.empty()) return 0; cur = udpIn.front(); udpIn.pop_front(); return cur.size(); }
  int read(uint8_t* b, size_t n) { size_t c = cur.size() < n ? cur.size() : n; memcpy(b, cur.data(), c); return c; }
  IPAddress remoteIP() { return udpPeer; }
};
