// YSF and FCS reflector client (Yaesu System Fusion), the YSF-mode counterpart of dextra (D-STAR reflectors).
//   YSF  UDP, reflector from the YSF host list by its numeric id (e.g. 00006): "YSFP"+callsign(10) poll every 5 s, the reflector answers
//        "YSFP"+name and that answer is the link; "YSFU"+callsign unlinks; voice = "YSFD" 155 bytes:
//        gateway(10) source(10) dest(10) counter<<1|end(1) + the 120-byte modem frame (sync, FICH, payload) at offset 35.
//   FCS  UDP 62500 to fcsNNN.xreflector.net (DNS), room 01..99: "PING"+callsign(6)+"FCSnnnrr" every 0.8 s, any 7- or 10-byte answer
//        links, then a 100-byte info packet; voice = 130 bytes: the 120-byte frame + counter byte + "FCSnnnrr"; "CLOSE      " unlinks.
// Frames are passed through unchanged in both directions (the FICH is not rewritten), which has to be proven with a real radio.
#pragma once
#include <Arduino.h>
#include <IPAddress.h>
namespace ysfnet {

enum class St : uint8_t { OFF, WAIT_WIFI, LINKING, LINKED, FAILED };
struct NetCall { char src[11] = {0}; uint32_t startMs = 0, lastMs = 0, frames = 0; bool txed = false; };

void begin();
void service(uint32_t now);
bool selectText(const char* text);      // YSF: "6" / "00006"; FCS: "1" / "001" / "001-05" / "00105" (room optional)
void setProto(bool fcs);                // serial helper
void cycleProto();                      // YSF <-> FCS (keeps nothing; the next typed number applies to the new protocol)
void cycleRoom();                       // FCS room 01 .. 99
bool pick(const char* recentCode);      // from the recent list
bool link();
bool linkManual(const char* ip, uint16_t port);   // serial test: link YSF to an arbitrary address (e.g. a fake reflector on the PC)                            // link to the selected target
void unlink();
bool wanted();
bool linked();
const char* message();
const char* target();                   // e.g. "00006 GR-HELLAS Zone A" or "FCS001-01"
const char* protoName();                // "YSF" or "FCS"
const char* roomLabel();                // "ROOM: 01" (FCS) or "-" (YSF)
int  recentCount();
const char* recentCode(int i);          // "Y00006" / "F00101"
const char* recentLabel(int i);         // text for the list
String searchJson(const char* q, int maxn);   // YSF reflectors by id prefix or name text: [{"id":"00500","n":"AU-XLX500"}]
IPAddress hostIp();                     // address of the linked reflector (0.0.0.0 if none)
const NetCall& lastCall();
const char* lastTxNote();

// RF side (called from the modem driver)
void onRfFrame(const uint8_t* f120);
void onRfLost();

}  // namespace ysfnet
