// P25 phase 1: modem frames <-> P25Reflector records. Follows MMDVMHost P25Control.cpp / P25Network.cpp (GPL v2, G4KLX),
// voice only (data units are ignored). The NAC is the standard 0x293.
#include "../devname.h"
#include "dv_link.h"
#include "../calib.h"
#include "../vendor/Defines.h"
#include "../vendor/P25Defines.h"
#include "../vendor/P25Audio.h"
#include "../vendor/P25Data.h"
#include "../vendor/P25NID.h"
#include "../vendor/P25LowSpeedData.h"
#include "../vendor/p25_records.h"
#include "../dmr/dmr_db.h"
#include "../modem/mmdvm.h"
#include "config.h"
#include "logtee.h"            // LAST include: from here on Serial is the logging tee (browser log viewer)

namespace dv {

static const uint32_t P25_NAC = 0x293U;

// where the 11 voice bytes go in each record, and the record templates (L1 = records 62..6A, L2 = 6B..73)
struct Rec { const uint8_t* tpl; uint8_t len, imbe; };
static const Rec L1[9] = { {REC62,22,10}, {REC63,14,1}, {REC64,17,5}, {REC65,17,5}, {REC66,17,5}, {REC67,17,5}, {REC68,17,5}, {REC69,17,5}, {REC6A,16,4} };
static const Rec L2[9] = { {REC6B,22,10}, {REC6C,14,1}, {REC6D,17,5}, {REC6E,17,5}, {REC6F,17,5}, {REC70,17,5}, {REC71,17,5}, {REC72,17,5}, {REC73,16,4} };

class P25Link : public Link {
public:
  P25Link() : Link(SEL_P25, "P25", hostdb::P25, 42010, 5000, 30000), nid(P25_NAC) {}
protected:
  uint8_t modemSpace() const override { return mmdvm::p25Space(); }
  void sendPoll() override { sendControl(0xF0); }
  void sendGoodbye() override { sendControl(0xF1); }

  // ── radio -> reflector ──
  void rfIdle() override { rfAudio = false; lastDuid = 0xFF; rfData.reset(); }

  void handleRf(uint8_t* d, int len) override {
    if (d[0] == TAG_LOST) { if (rfAudio) endRf(nullptr); rfIdle(); return; }
    if (len < 2 + (int)P25_TERM_FRAME_LENGTH_BYTES) return;
    const bool sync = d[1] == 0x01;
    if (!sync && !rfAudio && !calib::active()) return;
    uint8_t* f = d + 2;
    const bool valid = nid.decode(f);
    if (calib::active()) { calib::frame(valid); return; }       // offset calibration: only counted
    if (!rfAudio && !valid) return;
    uint8_t duid = nid.getDUID();
    if (!valid) {                                            // follow the normal order when the NID was damaged
      if (lastDuid == P25_DUID_HEADER || lastDuid == P25_DUID_LDU2) duid = P25_DUID_LDU1;
      else if (lastDuid == P25_DUID_LDU1) duid = P25_DUID_LDU2;
    }
    const bool longFrame = len >= 2 + (int)P25_LDU_FRAME_LENGTH_BYTES;
    if (duid == P25_DUID_HEADER) {
      if (!rfAudio) { rfData.reset(); rfData.decodeHeader(f); lastDuid = duid; }
    } else if (duid == P25_DUID_LDU1 && longFrame) {
      if (!rfAudio) {
        rfData.reset();
        if (!rfData.decodeLDU1(f)) { lastDuid = duid; return; }
        rfAudio = true; haveLdu = false;
        char src[12], dst[16];
        callsignFor(rfData.getSrcId(), src, sizeof src);
        snprintf(dst, sizeof dst, "%s %u", rfData.getLCF() == P25_LCF_GROUP ? "TG" : "ID", rfData.getDstId());
        rfHeard(src, dst);
      } else { flushRf(false); rfCount(); }
      keepLdu(f, P25_DUID_LDU1);
    } else if (duid == P25_DUID_LDU2 && longFrame) {
      if (!rfAudio) return;
      flushRf(false); rfCount();
      keepLdu(f, P25_DUID_LDU2);
    } else if (duid == P25_DUID_TERM || duid == P25_DUID_TERM_LC) {
      if (rfAudio) endRf(f);
      rfIdle(); lastDuid = duid;
    }
  }

  // ── reflector -> radio ──
  void netIdle() override { netAudio = false; memset(n1, 0, sizeof n1); memset(n2, 0, sizeof n2); memcpy(lastImbe, P25_NULL_IMBE, 11); }
  void netTimedOut() override { queueTerminator(); }

  void handlePacket(const uint8_t* p, int n, uint32_t) override {
    gotAnswer();
    if (p[0] == 0xF0) { linkedUp(); return; }
    if (!linked()) return;
    if (p[0] == 0x80) { if (netAudio) { queueTerminator(); netEnd(); netAudio = false; } return; }
    int unit = -1, idx = -1;
    if (p[0] >= 0x62 && p[0] <= 0x6A) { unit = 1; idx = p[0] - 0x62; }
    else if (p[0] >= 0x6B && p[0] <= 0x73) { unit = 2; idx = p[0] - 0x6B; }
    else return;
    const Rec& r = (unit == 1 ? L1 : L2)[idx];
    if (n < r.len) return;
    uint8_t* buf = unit == 1 ? n1 : n2;
    // a record of the other unit means the previous one is complete even if its last record was lost
    if (netAudio) { if (unit == 1 && idx == 0 && n2[200] == 0 && anyRecord(n2)) emit(2); }
    memcpy(buf + idx * 25, p, r.len);
    if (netAudio) netFrame();
    if (unit == 1 && idx == 8) { if (netAudio) emit(1); }
    else if (unit == 2 && idx == 8) {
      if (!netAudio) startNet();
      if (netAudio) emit(2);
    }
  }

private:
  void sendControl(uint8_t op) {
    uint8_t p[11]; p[0] = op; memset(p + 1, ' ', 10);
    const size_t n = strlen(devname::ownCall()); memcpy(p + 1, devname::ownCall(), n > 10 ? 10 : n);
    sendRaw(p, 11);
  }
  static void callsignFor(uint32_t id, char* out, size_t n) {
    if (id == devname::ownId()) strlcpy(out, devname::ownCall(), n);
    else if (!dmrdb::lookup(id, out, n)) snprintf(out, n, "%lu", (unsigned long)id);
  }
  // the radio's LDUs are sent one behind, as MMDVMHost does, so that the last one can carry the end record
  void keepLdu(uint8_t* f, uint8_t duid) {
    lsdRf.process(f);
    audio.process(f);
    memcpy(rfLdu, f, P25_LDU_FRAME_LENGTH_BYTES); haveLdu = true; lastDuid = duid; heldDuid = duid;
  }
  void flushRf(bool end) {
    if (!haveLdu) return;
    haveLdu = false;
    if (linked()) writeLdu(rfLdu, heldDuid == P25_DUID_LDU1, end);
  }
  void endRf(const uint8_t*) { flushRf(true); rfAudio = false; Serial.println("[P25] RF call ended"); }

  void writeLdu(const uint8_t* ldu, bool first, bool end) {
    uint8_t mi[16]; memset(mi, 0, sizeof mi); rfData.getMI(mi);
    for (int i = 0; i < 9; i++) {
      const Rec& r = (first ? L1 : L2)[i];
      uint8_t b[22]; memset(b, 0, sizeof b); memcpy(b, r.tpl, r.len);
      if (first) {
        if (i == 2) { b[1] = rfData.getLCF(); b[2] = rfData.getMFId(); }
        if (i == 3) put24(b + 1, (rfData.getLCF() == P25_LCF_GROUP && tg) ? tg : rfData.getDstId());   // group calls carry the linked talkgroup, whatever the radio is set to (as NXDN)
        if (i == 4) put24(b + 1, rfData.getSrcId());
      } else {
        if (i == 2) memcpy(b + 1, mi + 0, 3);
        if (i == 3) memcpy(b + 1, mi + 3, 3);
        if (i == 4) memcpy(b + 1, mi + 6, 3);
        if (i == 5) { b[1] = rfData.getAlgId(); b[2] = rfData.getKId() >> 8; b[3] = rfData.getKId(); }
      }
      if (i == 8) { b[1] = lsdRf.getLSD1(); b[2] = lsdRf.getLSD2(); }
      audio.decode(ldu, b + r.imbe, i);
      sendRaw(b, r.len);
    }
    if (end) sendRaw(REC80, sizeof REC80);
  }
  static void put24(uint8_t* p, uint32_t v) { p[0] = v >> 16; p[1] = v >> 8; p[2] = v; }

  static bool anyRecord(const uint8_t* u) { for (int i = 0; i < 9; i++) if (u[i * 25]) return true; return false; }

  void startNet() {
    const uint8_t lcf = n1[51], mfid = n1[52];
    const uint32_t dst = (n1[76] << 16) | (n1[77] << 8) | n1[78];
    const uint32_t src = (n1[101] << 16) | (n1[102] << 8) | n1[103];
    if (!src) return;                                           // joined in the middle: wait for a unit that has the IDs
    char call[12], to[16];
    callsignFor(src, call, sizeof call);
    snprintf(to, sizeof to, "%s %lu", lcf == P25_LCF_PRIVATE ? "ID" : "TG", (unsigned long)dst);
    if (!netBegin(call, to)) return;
    netAudio = true;
    netData.reset(); netData.setLCF(lcf); netData.setMFId(mfid); netData.setSrcId(src); netData.setDstId(dst);
    uint8_t b[1 + P25_HDR_FRAME_LENGTH_BYTES];
    memset(b, 0, sizeof b);
    sync(b + 1); nid.encode(b + 1, P25_DUID_HEADER); netData.encodeHeader(b + 1); busyBits(b + 1, P25_HDR_FRAME_LENGTH_BYTES * 8);
    netQueue(mmdvm::CMD_P25_HDR, b, sizeof b);
    emit(1);
  }
  void emit(int unit) {
    uint8_t* u = unit == 1 ? n1 : n2;
    const Rec* rs = unit == 1 ? L1 : L2;
    uint8_t b[1 + P25_LDU_FRAME_LENGTH_BYTES];
    memset(b, 0, sizeof b);
    uint8_t* f = b + 1;
    sync(f); nid.encode(f, unit == 1 ? P25_DUID_LDU1 : P25_DUID_LDU2);
    if (unit == 1) netData.encodeLDU1(f); else netData.encodeLDU2(f);
    for (int i = 0; i < 9; i++) {
      uint8_t* r = u + i * 25;
      if (r[0]) memcpy(lastImbe, r + rs[i].imbe, 11); else memcpy(r + rs[i].imbe, lastImbe, 11);     // a lost record repeats the last voice
      audio.encode(f, r + rs[i].imbe, i);
    }
    lsdNet.setLSD1(u[201]); lsdNet.setLSD2(u[202]); lsdNet.encode(f);
    busyBits(f, P25_LDU_FRAME_LENGTH_BYTES * 8);
    netQueue(mmdvm::CMD_P25_LDU, b, sizeof b);
    memset(u, 0, 225);
  }
  void queueTerminator() {
    if (!netAudio) return;
    uint8_t b[1 + P25_TERM_FRAME_LENGTH_BYTES];
    memset(b, 0, sizeof b);
    sync(b + 1); nid.encode(b + 1, P25_DUID_TERM); busyBits(b + 1, P25_TERM_FRAME_LENGTH_BYTES * 8);
    netQueue(mmdvm::CMD_P25_LDU, b, sizeof b);
  }
  static void sync(uint8_t* f) { memcpy(f, P25_SYNC_BYTES, P25_SYNC_LENGTH_BYTES); }
  static void busyBits(uint8_t* f, unsigned bits) {              // simplex hotspot: "inbound busy" (0 1) in every status symbol
    for (unsigned p = P25_SS0_START; p + 1 < bits; p += P25_INCREMENT) {
      f[p >> 3] &= ~(0x80 >> (p & 7));
      f[(p + 1) >> 3] |= 0x80 >> ((p + 1) & 7);
    }
  }

  CP25NID nid;
  CP25Audio audio;
  CP25Data rfData, netData;
  CP25LowSpeedData lsdRf, lsdNet;
  bool rfAudio = false, haveLdu = false, netAudio = false;
  uint8_t lastDuid = 0xFF, heldDuid = 0;
  uint8_t rfLdu[216];
  uint8_t n1[225] = {0}, n2[225] = {0}, lastImbe[11] = {0x04,0x0C,0xFD,0x7B,0xFB,0x7D,0xF2,0x7B,0x3D,0x9E,0x45};
};

Link& p25() { static P25Link* l = new P25Link(); return *l; }

}  // namespace dv
