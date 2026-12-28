#include "../devname.h"
// NXDN (4800 baud): modem frames <-> NXDNReflector "NXDND" packets. Follows MMDVMHost NXDNControl.cpp and the framing of
// NXDNGateway NXDNNetwork.cpp (GPL v2, G4KLX), voice only. The 33 voice bytes of an NXDND packet are the same layout as
// MMDVMHost's own network record: LICH, 4 SACCH bytes, then 2 x 14 bytes of voice or FACCH1.
// RAN: any RAN is accepted from the radio, and transmissions use the last one heard (1 until then). Calls to the reflector
// are sent with the linked talkgroup as destination, whatever group the radio is set to.
#include "dv_link.h"
#include "../calib.h"
#include "../vendor/Defines.h"
#include "../vendor/NXDNDefines.h"
#include "../vendor/NXDNLICH.h"
#include "../vendor/NXDNSACCH.h"
#include "../vendor/NXDNFACCH1.h"
#include "../vendor/NXDNLayer3.h"
#include "../vendor/NXDNAudio.h"
#include "../vendor/AMBEFEC.h"
#include "../vendor/dv_tables.h"
#include "../modem/mmdvm.h"
#include "config.h"
#include "logtee.h"            // LAST include: from here on Serial is the logging tee (browser log viewer)

namespace dv {

static const unsigned FACCH_A = NXDN_FSW_LENGTH_BITS + NXDN_LICH_LENGTH_BITS + NXDN_SACCH_LENGTH_BITS;
static const unsigned FACCH_B = FACCH_A + NXDN_FACCH1_LENGTH_BITS;
static const unsigned VOICE = NXDN_FSW_LICH_SACCH_LENGTH_BYTES;

static void scramble(uint8_t* f) { for (unsigned i = 0; i < NXDN_FRAME_LENGTH_BYTES; i++) f[i] ^= NXDN_SCRAMBLER[i]; }
static void addSync(uint8_t* f) { for (unsigned i = 0; i < NXDN_FSW_BYTES_LENGTH; i++) f[i] = (f[i] & ~NXDN_FSW_BYTES_MASK[i]) | NXDN_FSW_BYTES[i]; }
static void makeLich(CNXDNLICH& l, uint8_t usc, uint8_t option) {
  l.setRFCT(NXDN_LICH_RFCT_RDCH); l.setFCT(usc); l.setOption(option); l.setDirection(NXDN_LICH_DIRECTION_INBOUND);
}
static void idleSacch(CNXDNSACCH& s, uint8_t ran) { s.setRAN(ran); s.setStructure(NXDN_SR_SINGLE); s.setData(SACCH_IDLE); }

class NxdnLink : public Link {
public:
  NxdnLink() : Link(SEL_NXDN, "NXDN", hostdb::NXDN, 14050, 5000, 30000) {}
protected:
  uint8_t modemSpace() const override { return mmdvm::nxdnSpace(); }
  void sendPoll() override { sendControl('P'); }
  void sendGoodbye() override { sendControl('U'); }

  // ── radio -> reflector ──
  void rfIdle() override { rfAudio = false; rfMask = 0; rfL3.reset(); }

  void handleRf(uint8_t* d, int len) override {
    if (d[0] == TAG_LOST) { if (rfAudio) endRf(true); rfIdle(); return; }
    if (len < 2 + (int)NXDN_FRAME_LENGTH_BYTES) return;
    uint8_t buf[2 + NXDN_FRAME_LENGTH_BYTES];
    memcpy(buf, d, sizeof buf);
    uint8_t* f = buf + 2;
    scramble(f);
    if (calib::active()) { CNXDNSACCH s; calib::frame(s.decode(f)); return; }     // offset calibration: only counted
    CNXDNLICH lich;
    if (lich.decode(f)) lastLich = lich;
    if (lastLich.getDirection() == NXDN_LICH_DIRECTION_OUTBOUND) return;
    const uint8_t usc = lastLich.getFCT(), option = lastLich.getOption();
    if (usc == NXDN_LICH_USC_UDCH) return;                        // data calls are not forwarded

    CNXDNSACCH sacch;
    const bool sacchOk = sacch.decode(f);
    if (sacchOk) { if (sacch.getRAN()) ran = sacch.getRAN(); }
    else if (!rfAudio) return;

    uint8_t net[40]; memset(net, 0, sizeof net);
    if (usc == NXDN_LICH_USC_SACCH_NS) {                          // voice call header or release, in FACCH1
      CNXDNFACCH1 facch;
      if (!facch.decode(f, FACCH_A) && !facch.decode(f, FACCH_B)) return;
      uint8_t b[24]; facch.getData(b);
      CNXDNLayer3 l3; l3.decode(b, NXDN_FACCH1_LENGTH_BITS);
      const uint8_t type = l3.getMessageType();
      if (type == NXDN_MESSAGE_TYPE_TX_REL) { if (!rfAudio) { rfIdle(); return; } }
      else if (type != NXDN_MESSAGE_TYPE_VCALL) return;
      rfL3 = l3;
      CNXDNLICH nl; makeLich(nl, NXDN_LICH_USC_SACCH_NS, NXDN_LICH_STEAL_FACCH);
      net[0] = nl.getRaw();
      CNXDNSACCH s; idleSacch(s, ran); s.getRaw(net + 1);
      facch.getRaw(net + 5); facch.getRaw(net + 19);
      if (type == NXDN_MESSAGE_TYPE_TX_REL) { toReflector(net); rfIdle(); Serial.println("[NXDN] RF call ended"); }
      else if (!rfAudio) { startRf(); toReflector(net); }
      else toReflector(net);
      return;
    }

    if (!rfAudio) {                                               // late entry: find the call details in FACCH1 or in 4 SACCH pieces
      CNXDNFACCH1 facch; bool ok = false, haveInfo = false;
      if (option == NXDN_LICH_STEAL_FACCH) ok = facch.decode(f, FACCH_A) || facch.decode(f, FACCH_B);
      else if (option == NXDN_LICH_STEAL_FACCH1_1) ok = facch.decode(f, FACCH_A);
      else if (option == NXDN_LICH_STEAL_FACCH1_2) ok = facch.decode(f, FACCH_B);
      if (ok) {
        uint8_t b[24]; facch.getData(b);
        CNXDNLayer3 l3; l3.decode(b, NXDN_FACCH1_LENGTH_BITS);
        if (l3.getMessageType() != NXDN_MESSAGE_TYPE_VCALL) return;
        rfL3 = l3; haveInfo = true;
      }
      if (!haveInfo) {
        uint8_t m[4]; sacch.getData(m);
        switch (sacch.getStructure()) {
          case NXDN_SR_1_4: rfL3.decode(m, 18, 0);  rfMask = rfL3.getMessageType() == NXDN_MESSAGE_TYPE_VCALL ? 0x01 : 0; break;
          case NXDN_SR_2_4: rfMask |= 0x02; rfL3.decode(m, 18, 18); break;
          case NXDN_SR_3_4: rfMask |= 0x04; rfL3.decode(m, 18, 36); break;
          case NXDN_SR_4_4: rfMask |= 0x08; rfL3.decode(m, 18, 54); break;
          default: break;
        }
        if (rfMask != 0x0F || rfL3.getMessageType() != NXDN_MESSAGE_TYPE_VCALL) return;
      }
      startRf();
      uint8_t head[40]; memset(head, 0, sizeof head);
      CNXDNLICH nl; makeLich(nl, NXDN_LICH_USC_SACCH_NS, NXDN_LICH_STEAL_FACCH);
      head[0] = nl.getRaw();
      CNXDNSACCH s; idleSacch(s, ran); s.getRaw(head + 1);
      uint8_t msg[24]; memset(msg, 0, sizeof msg); rfL3.getData(msg);
      CNXDNFACCH1 hf; hf.setData(msg); hf.getRaw(head + 5); hf.getRaw(head + 19);
      toReflector(head);
    }

    // a voice frame: two halves, each 2 AMBE codewords or one FACCH1
    CNXDNLICH nl; makeLich(nl, NXDN_LICH_USC_SACCH_SS, option);
    net[0] = nl.getRaw();
    if (sacchOk) sacch.setRAN(ran);
    sacch.getRaw(net + 1);
    const bool voice1 = option == NXDN_LICH_STEAL_NONE || option == NXDN_LICH_STEAL_FACCH1_2;
    const bool voice2 = option == NXDN_LICH_STEAL_NONE || option == NXDN_LICH_STEAL_FACCH1_1;
    half(f, voice1, VOICE + 0, FACCH_A, net + 5);
    half(f, voice2, VOICE + 18, FACCH_B, net + 19);
    toReflector(net);
    rfCount();
  }

  // ── reflector -> radio ──
  void netIdle() override { netAudio = false; netMask = 0; netL3.reset(); }
  void netTimedOut() override {}                                   // the modem stops transmitting when the frames stop

  void handlePacket(const uint8_t* p, int n, uint32_t) override {
    if (n < 5 || memcmp(p, "NXDN", 4) != 0) return;
    gotAnswer();
    if (p[4] == 'P') { linkedUp(); return; }
    if (p[4] != 'D' || n < 43 || !linked()) return;
    const uint8_t* net = p + 10;
    const uint16_t src = (p[5] << 8) | p[6], dst = (p[7] << 8) | p[8];
    CNXDNLICH lich; lich.setRaw(net[0]);
    const uint8_t usc = lich.getFCT(), option = lich.getOption();
    if (usc == NXDN_LICH_USC_UDCH) return;
    lich.setDirection(NXDN_LICH_DIRECTION_INBOUND);

    uint8_t b[1 + NXDN_FRAME_LENGTH_BYTES]; memset(b, 0, sizeof b);
    uint8_t* f = b + 1;
    addSync(f);

    if (usc == NXDN_LICH_USC_SACCH_NS) {
      CNXDNLayer3 l3; l3.setData(net + 5, 10);
      const uint8_t type = l3.getMessageType();
      if (type == NXDN_MESSAGE_TYPE_VCALL) {
        if (netAudio || !startNet(src, dst)) return;
        netL3 = l3;
      } else if (type == NXDN_MESSAGE_TYPE_TX_REL) { if (!netAudio) return; }
      else return;
      lich.encode(f);
      CNXDNSACCH s; idleSacch(s, ran); s.encode(f);
      CNXDNFACCH1 facch; facch.setRaw(net + 5); facch.encode(f, FACCH_A); facch.encode(f, FACCH_B);
      scramble(f);
      netQueue(mmdvm::CMD_NXDN_DATA, b, sizeof b);
      netFrame();
      if (type == NXDN_MESSAGE_TYPE_TX_REL) { netEnd(); netAudio = false; }
      return;
    }

    if (!netAudio) {                                               // joined in the middle: collect the 4 SACCH pieces
      switch ((net[1] >> 6) & 0x03) {
        case NXDN_SR_1_4: netL3.decode(net + 2, 18, 0); netMask = netL3.getMessageType() == NXDN_MESSAGE_TYPE_VCALL ? 0x01 : 0; break;
        case NXDN_SR_2_4: netMask |= 0x02; netL3.decode(net + 2, 18, 18); break;
        case NXDN_SR_3_4: netMask |= 0x04; netL3.decode(net + 2, 18, 36); break;
        case NXDN_SR_4_4: netMask |= 0x08; netL3.decode(net + 2, 18, 54); break;
        default: break;
      }
      if (netMask != 0x0F || netL3.getMessageType() != NXDN_MESSAGE_TYPE_VCALL) return;
      if (!startNet(src, dst)) return;
      uint8_t h[1 + NXDN_FRAME_LENGTH_BYTES]; memset(h, 0, sizeof h);
      addSync(h + 1);
      CNXDNLICH hl; makeLich(hl, NXDN_LICH_USC_SACCH_NS, NXDN_LICH_STEAL_FACCH); hl.encode(h + 1);
      CNXDNSACCH s; idleSacch(s, ran); s.encode(h + 1);
      uint8_t msg[24]; memset(msg, 0, sizeof msg); netL3.getData(msg);
      CNXDNFACCH1 hf; hf.setData(msg); hf.encode(h + 1, FACCH_A); hf.encode(h + 1, FACCH_B);
      scramble(h + 1);
      netQueue(mmdvm::CMD_NXDN_DATA, h, sizeof h);
    }

    lich.encode(f);
    CNXDNSACCH s; s.setRaw(net + 1); s.setRAN(ran); s.encode(f);
    const bool voice1 = option == NXDN_LICH_STEAL_NONE || option == NXDN_LICH_STEAL_FACCH1_2;
    const bool voice2 = option == NXDN_LICH_STEAL_NONE || option == NXDN_LICH_STEAL_FACCH1_1;
    CNXDNAudio audio;
    if (voice1) audio.encode(net + 5, f + VOICE + 0);  else { CNXDNFACCH1 x; x.setRaw(net + 5);  x.encode(f, FACCH_A); }
    if (voice2) audio.encode(net + 19, f + VOICE + 18); else { CNXDNFACCH1 x; x.setRaw(net + 19); x.encode(f, FACCH_B); }
    scramble(f);
    netQueue(mmdvm::CMD_NXDN_DATA, b, sizeof b);
    netFrame();
  }

private:
  void sendControl(char op) {
    uint8_t p[17]; memcpy(p, "NXDN", 4); p[4] = op; memset(p + 5, ' ', 10);
    const size_t n = strlen(devname::ownCall()); memcpy(p + 5, devname::ownCall(), n > 10 ? 10 : n);
    p[15] = tg >> 8; p[16] = tg;
    sendRaw(p, 17);
  }
  // one 18-byte half of a radio frame -> 14 bytes of network record
  static void half(uint8_t* f, bool voice, unsigned voiceAt, unsigned facchAt, uint8_t* out) {
    if (voice) {
      CAMBEFEC fec; fec.regenerateYSFDN(f + voiceAt); fec.regenerateYSFDN(f + voiceAt + 9);
      CNXDNAudio audio; audio.decode(f + voiceAt, out);
    } else {
      CNXDNFACCH1 x; x.decode(f, facchAt); x.getRaw(out);
    }
  }
  void startRf() {
    rfAudio = true;
    rfSrc = rfL3.getSourceUnitId();
    char src[12], dst[16];
    snprintf(src, sizeof src, "ID %u", rfSrc);
    snprintf(dst, sizeof dst, "%s %u", rfL3.getIsGroup() ? "TG" : "ID", rfL3.getDestinationGroupId());
    rfHeard(src, dst);
  }
  void toReflector(const uint8_t* net) {
    if (!linked()) return;
    uint8_t p[43]; memset(p, 0, sizeof p); memcpy(p, "NXDND", 5);
    p[5] = rfSrc >> 8; p[6] = rfSrc; p[7] = tg >> 8; p[8] = tg;
    p[9] = 0x01;                                                   // group call
    if (net[0] == 0x81 || net[0] == 0x83) p[9] |= net[5] == 0x01 ? 0x04 : net[5] == 0x08 ? 0x08 : 0x00;      // start / end of call
    memcpy(p + 10, net, 33);
    sendRaw(p, 43);
  }
  void endRf(bool sendRelease) {                                   // the radio signal was lost: tell the reflector the call is over
    if (sendRelease && rfAudio) {
      uint8_t msg[24]; memset(msg, 0, sizeof msg); rfL3.getData(msg); msg[0] = NXDN_MESSAGE_TYPE_TX_REL;
      uint8_t net[40]; memset(net, 0, sizeof net);
      CNXDNLICH l; makeLich(l, NXDN_LICH_USC_SACCH_NS, NXDN_LICH_STEAL_FACCH); net[0] = l.getRaw();
      CNXDNSACCH s; idleSacch(s, ran); s.getRaw(net + 1);
      CNXDNFACCH1 x; x.setData(msg); x.getRaw(net + 5); x.getRaw(net + 19);
      toReflector(net);
    }
    rfAudio = false;
    Serial.println("[NXDN] RF call lost");
  }
  bool startNet(uint16_t src, uint16_t dst) {
    char s[12], d[16];
    snprintf(s, sizeof s, "ID %u", src); snprintf(d, sizeof d, "TG %u", dst);
    if (!netBegin(s, d)) return false;
    netAudio = true;
    return true;
  }

  CNXDNLICH lastLich;
  CNXDNLayer3 rfL3, netL3;
  bool rfAudio = false, netAudio = false;
  uint8_t rfMask = 0, netMask = 0, ran = 1;
  uint16_t rfSrc = 0;
};

Link& nxdn() { static NxdnLink* l = new NxdnLink(); return *l; }

}  // namespace dv
