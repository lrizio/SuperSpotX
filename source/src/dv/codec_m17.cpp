#include "../devname.h"
// M17 voice streams: modem frames <-> mrefd reflector packets. Follows MMDVMHost M17Control.cpp (the last release that had
// M17) and M17Gateway's M17Network.cpp (GPL v2, G4KLX). Needs hat firmware 1.6 or newer (see mmdvm::modeSupported).
// Any CAN is accepted from the radio, and transmissions use the last one heard (0 until then). Encrypted calls are ignored.
#include "dv_link.h"
#include "../calib.h"
#include <esp_random.h>
#include "../vendor/Defines.h"
#include "../vendor/M17Defines.h"
#include "../vendor/M17LSF.h"
#include "../vendor/M17CRC.h"
#include "../vendor/M17Utils.h"
#include "../vendor/M17Convolution.h"
#include "../vendor/Golay24128.h"
#include "../vendor/dv_tables.h"
#include "../modem/mmdvm.h"
#include "config.h"
#include "logtee.h"            // LAST include: from here on Serial is the logging tee (browser log viewer)

namespace dv {

static const unsigned SYNC = M17_SYNC_LENGTH_BYTES;
static inline bool getBit(const uint8_t* p, unsigned i) { return p[i >> 3] & (0x80 >> (i & 7)); }
static inline void putBit(uint8_t* p, unsigned i, bool b) { if (b) p[i >> 3] |= 0x80 >> (i & 7); else p[i >> 3] &= ~(0x80 >> (i & 7)); }
static void interleave(const uint8_t* in, uint8_t* out) {
  for (unsigned i = 0; i < M17_FRAME_LENGTH_BITS - M17_SYNC_LENGTH_BITS; i++)
    putBit(out, M17_INTERLEAVER[i] + M17_SYNC_LENGTH_BITS, getBit(in, i + M17_SYNC_LENGTH_BITS));
}
static void decorrelate(const uint8_t* in, uint8_t* out) { for (unsigned i = SYNC; i < M17_FRAME_LENGTH_BYTES; i++) out[i] = in[i] ^ M17_SCRAMBLER[i]; }
static void own9(char* out) { snprintf(out, 10, "%-7.7sH", devname::ownCall()); }          // "N0CALL H", as M17Gateway does for a hotspot

class M17Link : public Link {
public:
  M17Link() : Link(SEL_M17, "M17", hostdb::M17, 17010, 0, 30000) {}        // the reflector pings us
protected:
  uint8_t modemSpace() const override { return mmdvm::m17Space(); }
  bool isModule() const override { return true; }
  // while linking this is the connect request; once linked nothing needs to be polled
  void sendPoll() override { uint8_t p[11]; memcpy(p, "CONN", 4); encodeOwn(p + 4); p[10] = module; sendRaw(p, 11); }
  void sendGoodbye() override { uint8_t p[10]; memcpy(p, "DISC", 4); encodeOwn(p + 4); sendRaw(p, 10); }

  // ── radio -> reflector ──
  void rfIdle() override { rfState = Rf::LISTEN; lsf.reset(); collecting.reset(); }

  void handleRf(uint8_t* d, int len) override {
    if (d[0] == TAG_LOST) { if (rfState == Rf::AUDIO) endRf(); rfIdle(); return; }
    if (d[0] == TAG_EOT) { if (rfState == Rf::AUDIO) endRf(); rfIdle(); return; }
    if (len < 2 + (int)M17_FRAME_LENGTH_BYTES) return;
    uint8_t f[M17_FRAME_LENGTH_BYTES], tmp[M17_FRAME_LENGTH_BYTES];
    memcpy(f, d + 2, sizeof f); memcpy(tmp, f, sizeof f);
    decorrelate(f, tmp); memcpy(f, tmp, sizeof f);
    interleave(tmp, f);
    if (calib::active()) { if (d[0] != TAG_HEADER) calib::m17Frame(f + SYNC); return; }     // offset calibration: only counted
    CM17Convolution conv;

    if (d[0] == TAG_HEADER) {
      if (rfState == Rf::AUDIO) return;
      uint8_t setup[M17_LSF_LENGTH_BYTES];
      conv.decodeLinkSetup(f + SYNC, setup);
      if (!CM17CRC::checkCRC16(setup, M17_LSF_LENGTH_BYTES)) { rfState = Rf::LATE; return; }
      lsf.reset(); lsf.setLinkSetup(setup);
      startRf();
      return;
    }
    // stream frame: 4 Golay words carry one sixth of the link setup data
    unsigned l1, l2, l3, l4;
    const bool lichOk = CGolay24128::decode24128(f + SYNC + 0, l1) & CGolay24128::decode24128(f + SYNC + 3, l2) &
                        CGolay24128::decode24128(f + SYNC + 6, l3) & CGolay24128::decode24128(f + SYNC + 9, l4);
    if (rfState == Rf::REJECTED) return;
    if (lichOk) {
      uint8_t frag[M17_LICH_FRAGMENT_LENGTH_BYTES];
      CM17Utils::combineFragmentLICH(l1, l2, l3, l4, frag);
      collecting.setFragment(frag, (l4 >> 5) & 0x07);
      if (collecting.isValid()) {
        if (rfState != Rf::AUDIO) { lsf = collecting; collecting.reset(); startRf(); }
        else { lsf = collecting; collecting.reset(); }
      }
    }
    if (rfState != Rf::AUDIO) { if (rfState == Rf::LISTEN) rfState = Rf::LATE; return; }
    uint8_t frame[M17_FN_LENGTH_BYTES + M17_PAYLOAD_LENGTH_BYTES + 4];
    conv.decodeData(f + SYNC + M17_LICH_FRAGMENT_FEC_LENGTH_BYTES, frame);
    toReflector(frame, frame + 2);
    rfCount();
  }

  // ── reflector -> radio ──
  void netIdle() override { netAudio = false; }
  void netTimedOut() override { queueEot(); }

  void handlePacket(const uint8_t* p, int n, uint32_t) override {
    if (n < 4) return;
    if (!memcmp(p, "ACKN", 4)) { gotAnswer(); linkedUp(); return; }
    if (!memcmp(p, "NACK", 4)) { fail("the reflector refused the connection"); return; }
    if (!memcmp(p, "PING", 4)) { gotAnswer(); if (linked()) { uint8_t q[10]; memcpy(q, "PONG", 4); encodeOwn(q + 4); sendRaw(q, 10); } return; }
    if (!memcmp(p, "DISC", 4)) { if (linked()) closeByPeer("the reflector disconnected"); return; }
    if (n < 54 || memcmp(p, "M17 ", 4) != 0 || !linked()) return;
    gotAnswer();
    const uint16_t id = (p[4] << 8) | p[5];
    const uint8_t* d = p + 6;                                       // 28 bytes of link setup (no CRC), frame number, 16 bytes payload
    const uint16_t fn = (d[28] << 8) | d[29];
    CM17LSF in; { uint8_t b[M17_LSF_LENGTH_BYTES + 20]; memset(b, 0, sizeof b); memcpy(b, d, 28); in.setNetwork(b); }
    if (!netAudio) {
      if (fn & 0x8000) return;
      if (in.getPacketStream() != M17_STREAM_TYPE || in.getEncryptionType() != M17_ENCRYPTION_TYPE_NONE) return;
      const uint8_t type = in.getDataType();
      if (type != M17_DATA_TYPE_VOICE && type != M17_DATA_TYPE_VOICE_DATA) return;
      netSource = in.getSource();
      if (!netBegin(netSource.c_str(), in.getDest().c_str())) return;
      netAudio = true; streamId = id; netN = 0;
      netLsf = in; relayLsf();
      uint8_t b[1 + M17_FRAME_LENGTH_BYTES], t[M17_FRAME_LENGTH_BYTES];
      memset(b, 0, sizeof b); memset(t, 0, sizeof t);
      memcpy(t, M17_LINK_SETUP_SYNC_BYTES, SYNC);
      uint8_t setup[M17_LSF_LENGTH_BYTES + 4];
      netLsf.getLinkSetup(setup);
      CM17Convolution conv; conv.encodeLinkSetup(setup, t + SYNC);
      onAir(t, b + 1);
      netQueue(mmdvm::CMD_M17_LINK_SETUP, b, sizeof b);
    } else if (id != streamId) return;
    if (netN == 0) { netLsf = in; relayLsf(); }

    uint8_t b[1 + M17_FRAME_LENGTH_BYTES], t[M17_FRAME_LENGTH_BYTES];
    memset(b, 0, sizeof b); memset(t, 0, sizeof t);
    memcpy(t, M17_STREAM_SYNC_BYTES, SYNC);
    uint8_t frag[M17_LICH_FRAGMENT_LENGTH_BYTES + 2];
    netLsf.getFragment(frag, netN);
    frag[5] = (netN & 0x07) << 5;
    unsigned f1, f2, f3, f4;
    CM17Utils::splitFragmentLICH(frag, f1, f2, f3, f4);
    CM17Utils::combineFragmentLICHFEC(CGolay24128::encode24128(f1), CGolay24128::encode24128(f2), CGolay24128::encode24128(f3), CGolay24128::encode24128(f4), t + SYNC);
    uint8_t payload[M17_FN_LENGTH_BYTES + M17_PAYLOAD_LENGTH_BYTES + 4];
    memcpy(payload, d + 28, 2 + 16); payload[0] &= 0x7F;
    CM17Convolution conv; conv.encodeData(payload, t + SYNC + M17_LICH_FRAGMENT_FEC_LENGTH_BYTES);
    onAir(t, b + 1);
    netQueue(mmdvm::CMD_M17_STREAM, b, sizeof b);
    netN = (netN + 1) % 6;
    netFrame();
    if (fn & 0x8000) { queueEot(); netEnd(); netAudio = false; }
  }

private:
  enum class Rf : uint8_t { LISTEN, LATE, AUDIO, REJECTED };

  static void encodeOwn(uint8_t* out) { char c[10]; own9(c); CM17Utils::encodeCallsign(c, out); }
  static void onAir(const uint8_t* plain, uint8_t* out) {          // interleave then scramble; the sync word is not touched
    uint8_t t[M17_FRAME_LENGTH_BYTES]; memcpy(t, plain, sizeof t);
    interleave(plain, t);
    memcpy(out, plain, SYNC);
    decorrelate(t, out);
  }
  // MMDVMHost sends reflector calls to RF with the hotspot as source and the caller in the callsign "meta" field
  void relayLsf() {
    netLsf.setSource(devname::ownCall());
    netLsf.setCAN(can);
  }
  void startRf() {
    if (lsf.getPacketStream() != M17_STREAM_TYPE) { rfState = Rf::REJECTED; return; }
    const uint8_t type = lsf.getDataType();
    if (lsf.getEncryptionType() != M17_ENCRYPTION_TYPE_NONE || (type != M17_DATA_TYPE_VOICE && type != M17_DATA_TYPE_VOICE_DATA)) { rfState = Rf::REJECTED; return; }
    rfState = Rf::AUDIO; voiceOnly = type == M17_DATA_TYPE_VOICE; can = lsf.getCAN(); outId = 0;
    const std::string src = lsf.getSource(), dst = lsf.getDest();
    rfHeard(src.c_str(), dst.c_str());
  }
  void toReflector(const uint8_t* fnBytes, const uint8_t* payload) {
    if (!linked()) return;
    if (!outId) outId = (esp_random() % 0xFFFE) + 1;
    uint8_t p[54]; memset(p, 0, sizeof p); memcpy(p, "M17 ", 4); p[4] = outId >> 8; p[5] = outId;
    uint8_t b[M17_LSF_LENGTH_BYTES + 4]; lsf.getNetwork(b); memcpy(p + 6, b, 28);
    // the reflector only accepts calls addressed to itself
    if (refName[0]) { char dst[10]; snprintf(dst, sizeof dst, "%-8.8s%c", refName, module); CM17Utils::encodeCallsign(dst, p + 6); }
    p[34] = fnBytes[0]; p[35] = fnBytes[1];
    memcpy(p + 36, payload, 16);
    CM17CRC::encodeCRC16(p, 54);
    sendRaw(p, 54);
    lastFn = ((fnBytes[0] << 8) | fnBytes[1]) & 0x7FFF;
  }
  void endRf() {                                                   // one last frame of silence with the end bit set
    const uint16_t fn = ((lastFn + 1) & 0x7FFF) | 0x8000;
    const uint8_t h[2] = { (uint8_t)(fn >> 8), (uint8_t)fn };
    uint8_t pl[16]; memset(pl, 0, sizeof pl);
    memcpy(pl, voiceOnly ? M17_3200_SILENCE : M17_1600_SILENCE, 8);
    if (voiceOnly) memcpy(pl + 8, M17_3200_SILENCE, 8);
    toReflector(h, pl);
    rfState = Rf::LISTEN; outId = 0;
    Serial.println("[M17] RF call ended");
  }
  void queueEot() {
    if (!netAudio) return;
    uint8_t b[1 + M17_FRAME_LENGTH_BYTES]; b[0] = 0;
    for (unsigned i = 0; i < M17_FRAME_LENGTH_BYTES; i += SYNC) memcpy(b + 1 + i, M17_EOT_SYNC_BYTES, SYNC);
    netQueue(mmdvm::CMD_M17_EOT, b, sizeof b);
  }

  CM17LSF lsf, collecting, netLsf;
  Rf rfState = Rf::LISTEN;
  std::string netSource;
  bool netAudio = false, voiceOnly = true;
  uint8_t netN = 0, can = 0;
  uint16_t streamId = 0, outId = 0, lastFn = 0;
};

Link& m17() { static M17Link* l = new M17Link(); return *l; }

}  // namespace dv
