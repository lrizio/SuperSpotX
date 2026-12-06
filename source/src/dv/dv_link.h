// P25, NXDN and M17 reflector links. One shared UDP link (states, reflector selection, recents, half-duplex transmit queue)
// with one small subclass per mode that turns modem frames into reflector packets and back. The over-the-air coding is
// MMDVMHost's own (src/vendor, GPL v2).
//   P25   P25Reflector: poll F0+callsign(10) every 5 s (echoed back = linked), unlink F1+callsign, voice records 62..73, end 80.
//   NXDN  NXDNReflector: "NXDNP"+callsign(10)+talkgroup(2) every 5 s (echoed), "NXDNU" unlinks, voice "NXDND" 43 bytes.
//   M17   mrefd: "CONN"+callsign(6)+module -> "ACKN" / "NACK", "PING" -> "PONG"+callsign, "DISC"; voice "M17 " 54 bytes.
#pragma once
#include <Arduino.h>
#include <IPAddress.h>
#include <WiFiUdp.h>
#include <Preferences.h>
#include "../hostdb.h"

namespace dv {

enum : int { SEL_P25 = 4, SEL_NXDN = 5, SEL_M17 = 6 };          // mode numbers used by the UI, the web page and the profiles
enum class St : uint8_t { OFF, WAIT_WIFI, LINKING, LINKED, FAILED };
struct NetCall { char src[12] = {0}; uint32_t startMs = 0, lastMs = 0, frames = 0; bool txed = false; };

class Link {
public:
  Link(int sel, const char* tag, hostdb::Set hostSet, uint16_t localPort, uint32_t pollMs, uint32_t deadMs);
  void begin();
  void service(uint32_t now);
  bool selectText(const char* text);   // P25 / NXDN: "5057" (from the list) or "5057@host:port"; M17: "VK7 C", "M17-VK7 C", "host:port C"
  bool link();
  void unlink();
  void cycleModule();                  // M17 only: A .. Z

  bool wanted() const { return isWanted; }
  bool linked() const { return st == St::LINKED; }
  const char* message() const { return msg; }
  const char* target() const { return tgt; }          // "5057 VK7 TAS", "M17-VK7 C"
  const char* selection() const { return sel; }       // the text that selects this target again (recents, profiles)
  const char* name() const { return tag; }            // "P25", "NXDN", "M17"
  const char* moduleLabel() const;                    // "MODULE: C" (M17), "-" otherwise
  int modeSel() const { return mySel; }
  int recentCount() const { return nRecents; }
  const char* recentCode(int i) const { return (i >= 0 && i < nRecents) ? recents[i] : ""; }
  const char* recentLabel(int i) const;
  String searchJson(const char* q, int maxn) const;
  IPAddress hostIp() const { return st == St::LINKED ? refIp : IPAddress(0, 0, 0, 0); }
  const NetCall& lastCall() const { return call; }
  const char* lastTxNote() const { return txNote; }

  // RF side (called from the modem driver). d[0] = TAG_*, d[1..] = the modem's payload (flag byte, frame, maybe 2 RSSI bytes).
  void onRf(uint8_t* d, int len);

protected:
  virtual void sendPoll() = 0;
  virtual void sendGoodbye() = 0;
  virtual void handlePacket(const uint8_t* p, int n, uint32_t now) = 0;
  virtual void handleRf(uint8_t* d, int len) = 0;
  virtual void rfIdle() = 0;                        // forget any RF call in progress
  virtual void netIdle() = 0;                       // forget any reflector call in progress
  virtual void netTimedOut() = 0;                   // the reflector call stopped without an end frame
  virtual uint8_t modemSpace() const = 0;
  virtual bool isModule() const { return false; }
  virtual void tick(uint32_t now) { (void)now; }

  void sendRaw(const uint8_t* p, int n);
  void linkedUp();
  void fail(const char* why);
  void closeByPeer(const char* why) { fail(why); }
  // reflector call -> RF
  bool netBegin(const char* src, const char* dst);   // a new reflector call; false = ignore it (RF is busy)
  void netQueue(uint8_t cmd, const uint8_t* frame, int len);
  void netFrame() { lastNetMs = millis(); call.lastMs = lastNetMs; call.frames++; updateHeard(); }
  void netEnd() { netEnded = true; }
  // RF call bookkeeping for the heard list
  void rfHeard(const char* src, const char* dst);
  void rfCount();

  const char* tag;
  char     sel[48] = "";
  char     host[48] = "";
  uint16_t port = 0;
  uint32_t tg = 0;                                  // P25 / NXDN talkgroup
  char     refName[10] = "";                        // M17 reflector name ("M17-VK7")
  char     module = 'A';

private:
  enum class Tx : uint8_t { IDLE, BUFFERING, TX, TAIL };
  struct Item { uint8_t cmd, len; uint8_t d[220]; };     // the largest is a P25 voice unit: flag byte + 216
  static const int RING = 64;
  void startSession();
  void serviceTx(uint32_t now);
  void toIdle();
  void endNetTx(const char* why);
  bool parse(const char* text);
  void refreshTarget();
  void addRecent();
  void updateHeard();
  const DvHost* find(const char* id) const;

  const int mySel;
  const hostdb::Set hostSet;
  const uint16_t localPort;
  const uint32_t pollMs, deadMs;
  Preferences prefs;
  WiFiUDP udp;
  bool udpOpen = false, isWanted = false;
  St st = St::OFF;
  char tgt[48] = "", msg[80] = "no reflector selected", txNote[48] = "";
  IPAddress refIp;
  uint32_t stepAt = 0, nextPoll = 0, lastRx = 0, retryAt = 0, txNoteMs = 0;
  int tries = 0;
  NetCall call;
  Tx tx = Tx::IDLE;
  Item* ring = nullptr;
  int rHead = 0, rCount = 0, space = 0;
  bool netEnded = false, netTimedOutDone = false;
  uint32_t hdrMs = 0, lastNetMs = 0, txStartMs = 0, tailMs = 0, doneMs = 0, lastSeq = 0, rfFrames = 0, lastRfMs = 0;
  char recents[8][48];
  int nRecents = 0;
protected:
  void gotAnswer() { lastRx = millis(); }
};

Link& p25();
Link& nxdn();
Link& m17();
Link* forSel(int sel);          // nullptr for D-STAR / YSF / DMR
Link* active();                 // the link of the mode the modem is in, nullptr for D-STAR / YSF / DMR
void beginAll();
void serviceAll(uint32_t now);
void unlinkAll();

}  // namespace dv
