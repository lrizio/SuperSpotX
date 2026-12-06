// PC round-trip test of the P25 / NXDN / M17 code (the real src/dv and src/vendor files, with the hardware stubbed).
//   1. a reflector call goes in as network packets and comes out as the radio frames the modem would transmit
//   2. those radio frames are played back as if a radio had sent them, and must come out as the same network packets
// This proves the two directions agree with each other. It does NOT prove they agree with a real radio or reflector.
//   sh tools/dvtest/run.sh
#include <vector>
#include <deque>
#include "dv/dv_link.h"
#include "modem/mmdvm.h"
#include "app.h"
#include <WiFiUdp.h>
#include "vendor/p25_records.h"
#include "vendor/NXDNDefines.h"
#include "vendor/NXDNLICH.h"
#include "vendor/NXDNSACCH.h"
#include "vendor/NXDNFACCH1.h"
#include "vendor/NXDNAudio.h"
#include "vendor/AMBEFEC.h"
#include "vendor/M17Utils.h"
#include "vendor/Defines.h"

typedef std::vector<uint8_t> Bytes;
SerialShim Serial;
std::deque<Bytes> udpSent, udpIn;
IPAddress udpPeer(10, 0, 0, 1);
static uint32_t nowMs = 100000;
uint32_t millis() { return nowMs; }
static int curSel = 4;
int appModeSel() { return curSel; }
namespace wifimgr { bool connected() { return true; } }
namespace echo { bool busy() { return false; } }
namespace dmrdb { bool lookup(uint32_t, char*, size_t) { return false; } }

static std::vector<std::pair<uint8_t, Bytes>> rfOut;     // (modem command, data) the firmware asked the modem to transmit
static std::string lastHeardCall, lastHeardTo;
namespace mmdvm {
static Info inf;
static RfConfig rc;
const Info& info() { inf.cfg = CfgState::DONE; inf.activityMs = 0; return inf; }
RfConfig& config() { return rc; }
uint8_t statusFlags() { return 0; }
uint32_t statusSeq() { static uint32_t s = 0; return ++s; }
uint8_t p25Space() { return 20; }
uint8_t nxdnSpace() { return 20; }
uint8_t m17Space() { return 20; }
bool modeSupported(int) { return true; }
bool sendFrame(uint8_t cmd, const uint8_t* d, int n) { rfOut.push_back({cmd, Bytes(d, d + n)}); return true; }
void pushHeardNet(uint8_t, const char* c, const char*, const char* to, const char*, const char*) { lastHeardCall = c; lastHeardTo = to; }
void updateHeardNet(uint16_t) {}
void pushHeardRf(uint8_t, const char* c, const char* to) { lastHeardCall = c; lastHeardTo = to; }
void updateHeardRf(uint8_t, uint16_t) {}
}

static int fails = 0;
static void check(bool ok, const char* what) { printf("  %s  %s\n", ok ? "pass" : "FAIL", what); if (!ok) fails++; }
static uint32_t rnd = 1;
static uint8_t rb() { rnd = rnd * 1103515245u + 12345u; return rnd >> 16; }

static void step(dv::Link& l, int ms) { for (int t = 0; t < ms; t += 10) { nowMs += 10; l.service(nowMs); } }
static void deliver(dv::Link& l, const Bytes& p, int ms = 20) { udpIn.push_back(p); step(l, ms); }
static void linkUp(dv::Link& l, const char* sel, const Bytes& answer) {
  check(l.selectText(sel), "reflector selected");
  l.link(); step(l, 20); deliver(l, answer);
  check(l.linked(), "linked after the reflector answered");
  udpSent.clear(); rfOut.clear();
}
static void radio(dv::Link& l, uint8_t tag, const Bytes& modemData, int ms) {   // modemData[0] = flag byte, then the frame
  Bytes d; d.push_back(tag); d.insert(d.end(), modemData.begin(), modemData.end());
  if (d.size() > 1) d[1] = 0x01;                                              // the modem's "sync found" flag
  d.reserve(d.size() + 4);
  l.onRf(d.data(), d.size());
  step(l, ms);
}

// ───────────────────────── P25 ─────────────────────────
static const uint8_t* const REC[18] = { REC62,REC63,REC64,REC65,REC66,REC67,REC68,REC69,REC6A,REC6B,REC6C,REC6D,REC6E,REC6F,REC70,REC71,REC72,REC73 };
static const int RLEN[18] = { 22,14,17,17,17,17,17,17,16, 22,14,17,17,17,17,17,17,16 };
static const int RIMBE[18] = { 10,1,5,5,5,5,5,5,4, 10,1,5,5,5,5,5,5,4 };

static void testP25() {
  printf("P25\n");
  curSel = 4; dv::Link& l = dv::p25(); l.begin();
  linkUp(l, "505@10.0.0.1:41000", Bytes(11, 0xF0));
  const uint32_t dst = 505, src = 5054000;
  std::vector<Bytes> sent;
  for (int sf = 0; sf < 3; sf++)
    for (int i = 0; i < 18; i++) {
      Bytes r(REC[i], REC[i] + RLEN[i]);
      if (i == 2) { r[1] = 0; r[2] = 0; }
      if (i == 3) { r[1] = dst >> 16; r[2] = dst >> 8; r[3] = dst; }
      if (i == 4) { r[1] = src >> 16; r[2] = src >> 8; r[3] = src; }
      if (i == 14) { r[1] = 0x80; r[2] = 0; r[3] = 0; }                        // not encrypted
      for (int k = 0; k < 11; k++) r[RIMBE[i] + k] = rb();
      sent.push_back(r); deliver(l, r);
    }
  deliver(l, Bytes(REC80, REC80 + 17), 2500);
  check(lastHeardCall == "5054000" && lastHeardTo == "TG 505", "reflector call shows the caller and talkgroup");
  check(rfOut.size() == 8 && rfOut[0].first == mmdvm::CMD_P25_HDR && rfOut[0].second.size() == 100 && rfOut[1].second.size() == 217 &&
        rfOut.back().second.size() == 19, "radio frames: header, 6 voice units, terminator");
  printf("    rf:"); for (auto& f : rfOut) printf(" %02x/%zu", f.first, f.second.size()); puts("");
  std::vector<std::pair<uint8_t, Bytes>> air = rfOut;
  udpSent.clear(); rfOut.clear(); nowMs += 3000; step(l, 100); udpSent.clear();
  for (auto& f : air) radio(l, f.first == mmdvm::CMD_P25_HDR ? TAG_HEADER : TAG_DATA, f.second, 180);
  std::vector<Bytes> back;
  for (auto& p : udpSent) if (p[0] >= 0x62 && p[0] <= 0x80) back.push_back(p);
  printf("    back:"); for (auto& p : back) printf(" %02x", p[0]); puts("");
  check(lastHeardTo == "TG 505", "radio call shows the talkgroup");
  check(back.size() == sent.size() + 1 && back.back()[0] == 0x80, "all records come back, ending with the end record");
  int voiceBad = 0, idBad = 0;
  for (size_t n = 0; n < sent.size() && n < back.size(); n++) {
    const int i = n % 18;
    if (back[n][0] != sent[n][0] || (int)back[n].size() != RLEN[i]) { voiceBad++; continue; }
    if (memcmp(&back[n][RIMBE[i]], &sent[n][RIMBE[i]], 11)) voiceBad++;
    if ((i == 3 || i == 4) && memcmp(&back[n][1], &sent[n][1], 3)) idBad++;
  }
  check(voiceBad == 0, "voice (IMBE) bytes identical in all 54 records");
  check(idBad == 0, "caller ID and talkgroup identical");
  l.unlink();
}

// ───────────────────────── NXDN ─────────────────────────
static void nxdnHalfVoice(uint8_t* out14) {                  // 14 record bytes that a real radio frame could carry
  uint8_t air[18]; for (int k = 0; k < 18; k++) air[k] = rb();
  CAMBEFEC fec; fec.regenerateYSFDN(air); fec.regenerateYSFDN(air + 9);
  CNXDNAudio a; a.decode(air, out14);
}
static Bytes nxdnPacket(uint16_t src, uint16_t dst, const uint8_t* net) {
  Bytes p(43, 0); memcpy(p.data(), "NXDND", 5); p[5] = src >> 8; p[6] = src; p[7] = dst >> 8; p[8] = dst; p[9] = 1; memcpy(&p[10], net, 33); return p;
}
static void nxdnControl(uint8_t* net, uint8_t type, uint16_t src, uint16_t dst) {
  memset(net, 0, 33);
  CNXDNLICH l; l.setRFCT(NXDN_LICH_RFCT_RDCH); l.setFCT(NXDN_LICH_USC_SACCH_NS); l.setOption(NXDN_LICH_STEAL_FACCH); l.setDirection(NXDN_LICH_DIRECTION_INBOUND);
  net[0] = l.getRaw();
  CNXDNSACCH s; s.setRAN(1); s.setStructure(NXDN_SR_SINGLE); s.setData(SACCH_IDLE); s.getRaw(net + 1);
  uint8_t msg[24] = {0}; msg[0] = type; msg[2] = 0x20; msg[3] = src >> 8; msg[4] = src; msg[5] = dst >> 8; msg[6] = dst;
  CNXDNFACCH1 f; f.setData(msg); f.getRaw(net + 5); f.getRaw(net + 19);
}
static void testNxdn() {
  printf("NXDN\n");
  curSel = 5; dv::Link& l = dv::nxdn(); l.begin();
  Bytes ans(17, 0); memcpy(ans.data(), "NXDNP", 5);
  nowMs += 5000;
  linkUp(l, "505@10.0.0.1:41400", ans);
  std::vector<Bytes> sent;
  uint8_t net[33];
  nxdnControl(net, NXDN_MESSAGE_TYPE_VCALL, 1234, 505); sent.push_back(nxdnPacket(1234, 505, net));
  for (int n = 0; n < 20; n++) {
    memset(net, 0, 33);
    CNXDNLICH li; li.setRFCT(NXDN_LICH_RFCT_RDCH); li.setFCT(NXDN_LICH_USC_SACCH_SS); li.setOption(NXDN_LICH_STEAL_NONE); li.setDirection(NXDN_LICH_DIRECTION_INBOUND);
    net[0] = li.getRaw();
    CNXDNSACCH s; s.setRAN(1); s.setStructure(3 - n % 4); uint8_t d[3] = {0, 0, 0}; s.setData(d); s.getRaw(net + 1);
    nxdnHalfVoice(net + 5); nxdnHalfVoice(net + 19);
    sent.push_back(nxdnPacket(1234, 505, net));
  }
  nxdnControl(net, NXDN_MESSAGE_TYPE_TX_REL, 1234, 505); sent.push_back(nxdnPacket(1234, 505, net));
  for (auto& p : sent) deliver(l, p, 80);
  step(l, 2500);
  check(lastHeardCall == "ID 1234" && lastHeardTo == "TG 505", "reflector call shows the caller and talkgroup");
  check(rfOut.size() == sent.size() && rfOut[0].first == mmdvm::CMD_NXDN_DATA && rfOut[0].second.size() == 49, "one radio frame per packet");
  std::vector<std::pair<uint8_t, Bytes>> air = rfOut;
  udpSent.clear(); rfOut.clear(); nowMs += 3000; step(l, 100); udpSent.clear();
  lastHeardCall = "";
  for (auto& f : air) radio(l, TAG_DATA, f.second, 80);
  std::vector<Bytes> back;
  for (auto& p : udpSent) if (p.size() == 43) back.push_back(p);
  check(lastHeardCall == "ID 1234" && lastHeardTo == "TG 505", "radio call shows the caller and talkgroup");
  check(back.size() == sent.size(), "all packets come back");
  int voiceBad = 0, headBad = 0;
  for (size_t n = 0; n < sent.size() && n < back.size(); n++) {
    if (memcmp(&back[n][5], &sent[n][5], 4) || back[n][10] != sent[n][10]) headBad++;
    if (n > 0 && n + 1 < sent.size()) { if (memcmp(&back[n][15], &sent[n][15], 28)) voiceBad++; }
    else if (memcmp(&back[n][15], &sent[n][15], 10)) voiceBad++;                  // header / release: the 10 message bytes
  }
  check(voiceBad == 0, "voice and call-control bytes identical");
  check(headBad == 0, "IDs and frame type identical");
  check(back.size() > 1 && (back[0][9] & 0x04) && (back.back()[9] & 0x08), "start and end of call flagged for the reflector");
  l.unlink();
}

// ───────────────────────── M17 ─────────────────────────
static void testM17() {
  printf("M17\n");
  curSel = 6; dv::Link& l = dv::m17(); l.begin();
  nowMs += 5000;
  check(l.selectText("VK7C"), "short form VK7C is accepted");
  check(std::string(l.selection()) == "M17-VK7 C", "it means M17-VK7 module C");
  udpSent.clear();
  l.selectText("10.0.0.1:17000 C");
  l.link(); step(l, 20);
  check(!udpSent.empty() && udpSent[0].size() == 11 && !memcmp(udpSent[0].data(), "CONN", 4) && udpSent[0][10] == 'C', "CONN with module C");
  deliver(l, Bytes{'A','C','K','N'});
  check(l.linked(), "linked after ACKN");
  udpSent.clear();
  Bytes ping{'P','I','N','G',0,0,0,0,0,0}; deliver(l, ping);
  check(!udpSent.empty() && udpSent.back().size() == 10 && !memcmp(udpSent.back().data(), "PONG", 4), "PING answered with PONG");
  udpSent.clear(); rfOut.clear();
  std::vector<Bytes> sent;
  for (int n = 0; n < 24; n++) {
    Bytes p(54, 0); memcpy(p.data(), "M17 ", 4); p[4] = 0xAB; p[5] = 0xCD;
    CM17Utils::encodeCallsign("ALL", &p[6]); CM17Utils::encodeCallsign("VK3ABC", &p[12]);
    p[18] = 0x00; p[19] = 0x05;                                                    // stream, voice, not encrypted
    const uint16_t fn = n | (n == 23 ? 0x8000 : 0); p[34] = fn >> 8; p[35] = fn;
    for (int k = 0; k < 16; k++) p[36 + k] = rb();
    sent.push_back(p); deliver(l, p, 40);
  }
  step(l, 2500);
  check(lastHeardCall == "VK3ABC", "reflector call shows the caller");
  check(rfOut.size() == 26 && rfOut[0].first == mmdvm::CMD_M17_LINK_SETUP && rfOut[1].first == mmdvm::CMD_M17_STREAM &&
        rfOut.back().first == mmdvm::CMD_M17_EOT && rfOut[0].second.size() == 49, "radio frames: link setup, 24 voice, end");
  std::vector<std::pair<uint8_t, Bytes>> air = rfOut;
  udpSent.clear(); rfOut.clear(); nowMs += 3000; step(l, 100); udpSent.clear();
  lastHeardCall = "";
  for (auto& f : air) radio(l, f.first == mmdvm::CMD_M17_LINK_SETUP ? TAG_HEADER : f.first == mmdvm::CMD_M17_EOT ? TAG_EOT : TAG_DATA, f.second, 40);
  std::vector<Bytes> back;
  for (auto& p : udpSent) if (p.size() == 54) back.push_back(p);
  check(lastHeardCall.rfind("N0CALL", 0) == 0, "radio call decoded (the relayed frames carry the hotspot's callsign)");
  check(back.size() == 25, "24 voice frames plus the closing frame come back");
  int bad = 0, fnBad = 0;
  for (size_t n = 0; n < 23 && n < back.size(); n++) {
    if (memcmp(&back[n][36], &sent[n][36], 16)) bad++;
    if (memcmp(&back[n][34], &sent[n][34], 2)) fnBad++;
  }
  check(bad == 0, "voice (Codec2) bytes identical");
  check(fnBad == 0, "frame numbers identical");
  check(!back.empty() && (back.back()[34] & 0x80), "last frame has the end bit");
  l.unlink();
}

int main() {
  testP25();
  testNxdn();
  testM17();
  printf("\n%s (%d failed)\n", fails ? "FAILED" : "ALL PASSED", fails);
  return fails ? 1 : 0;
}
