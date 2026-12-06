// D-STAR reflector client: DExtra (XRFnnn, UDP 30001), DCS (DCSnnn / XLXnnn, UDP 30051) and DPlus (REFnnn, UDP 20001).
// Links this hotspot's D-STAR module to a reflector module so RF voice goes out to the reflector and reflector voice is transmitted on RF.
// The protocol follows from the name prefix. Formats (ircDDBGateway / xlxd):
//   DExtra  LINK 11 B: callsign(8) + local module + reflector module + 0, reply 14 B "...ACK\0"/"NAK"; POLL 9 B; DSVT header 56 B / voice 27 B
//   DCS     LINK 519 B (same first 10 bytes), reply 14 B ACK/NAK; POLL 17 B; one 100-byte "0001" packet per voice frame (header repeated)
//   DPlus   register our IP with auth.dstargateway.org (TCP 20001), then 05 00 18 00 01 -> echo, 28-byte login -> 08 C0 04 00 "OKRW";
//           POLL 03 60 00; DSVT-in-DPlus header 58 B / voice 29 B / last 32 B; the module is learned from the headers we send
// Receiving from a reflector transmits on RF while linked (no ARM TX needed).
#pragma once
#include <Arduino.h>
#include <IPAddress.h>
namespace dextra {

enum class St : uint8_t { OFF, WAIT_WIFI, LINKING, LINKED, FAILED };

struct RefCall { char my[9] = {0}, sfx[5] = {0}; uint32_t startMs = 0, lastMs = 0, frames = 0; bool txed = false; };

void begin();                                        // load the saved reflector, recents and auto-link flag from NVS
bool link(const char* name, char module);            // e.g. ("XRF757", 'D') or ("DCS001", 'C') or ("REF030", 'C'); false if not in the host tables
void unlink();
bool select(const char* name, char module);          // choose the target without linking (validated against the host table, saved)
bool selectText(const char* text);                   // typed: "757" (uses the PROTO choice), "DCS757", "ref30c", "xrf757 b" ...
void setModule(char m);                              // choose the target module directly (A..Z)
void cycleModule();                                  // target module A -> B -> ... -> Z -> A
void cycleProto();                                   // PROTO button: XRF -> DCS -> REF (keeps the number if the host exists)
const char* protoPrefix();                           // "XRF", "DCS" or "REF": what a bare number means
bool wanted();                                       // user wants a link (it may still be connecting)
void service(uint32_t now);

// RF -> reflector (called from the modem driver with the received D-STAR frames)
void onRfHeader(const uint8_t* h41);
void onRfData(const uint8_t* d12);
void onRfEnd();

St state();
const char* message();
const char* target();                                // "XRF757 D" or ""
const char* name();                                  // "XRF757" or ""
char module();
bool linked();
int recentCount();                                   // up to 8 reflector modules linked before, newest first
const char* recent(int i);                           // "XRF757 D"
String searchJson(const char* type, const char* q, int maxn);   // type "xrf" | "dcs" | "ref": [{"n":"XRF757","ip":"..."}]
IPAddress hostIp();                                  // address of the linked reflector (0.0.0.0 if none)
const RefCall& lastCall();
const char* lastTxNote();                            // why the last reflector call was not transmitted ("" = it was)

}  // namespace dextra
