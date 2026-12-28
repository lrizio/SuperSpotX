// DMR network client: the MMDVM "Homebrew" repeater/hotspot protocol over UDP (used by BrandMeister, DMR+ IPSC2, TGIF, HBlink ...).
// Session: RPTL (login) -> RPTACK + 4-byte salt -> RPTK (SHA-256 of salt+password) -> RPTACK -> RPTC (302-byte configuration) -> RPTACK ->
// [RPTO options, DMR+ static talkgroups] -> RPTACK -> RPTPING every 5 s / MSTPONG. DMRD packets (55 bytes) carry the voice/data bursts.
// Voice is carried both ways by dmr_voice.cpp. Nothing is ever connected unless the user enables it (default DISABLED).
#pragma once
#include <Arduino.h>
#include <IPAddress.h>

namespace dmrnet {

enum class St : uint8_t { OFF, WAIT_WIFI, LOGIN, AUTH, CONFIG, OPTIONS, UP, FAILED };

struct NetCall {                         // the latest call heard FROM the network
  uint32_t src = 0, dst = 0;
  uint8_t  slot = 0;                     // 1 or 2
  bool     group = true;
  uint32_t frames = 0, lastMs = 0;
};

void begin();                            // load the target (web settings, else dmr_secrets.h); stays disabled unless it was on
bool saveNetwork(const char* host, uint16_t port, const char* password, const char* options, const char* name);   // empty host: forget; restart to apply
String savedPassword();                  // the password in use (never sent to the browser)
const char* host();
uint16_t port();
const char* defaultOptions();
bool hasPassword();
int source();                            // 0 none, 1 web page, 2 dmr_secrets.h
void setTarget(const char* host, uint16_t port, uint32_t id, const char* password, const char* options, const char* name);
void enable(bool on);
bool enabled();
void service(uint32_t now);              // call every loop
bool sendDmrd(uint8_t seq, uint32_t src, uint32_t dst, uint8_t flags, uint32_t streamId, const uint8_t* burst33);   // false if not connected

enum { RECENT_MAX = 8 };
bool setTalkgroup(uint32_t tg);          // static talkgroup asked of the master (saved; reconnects if on). 0 = the default list
bool universal();                         // universal channel: group calls from the radio go to the selected talkgroup, whatever the channel sends
void setUniversal(bool on);
uint32_t txDst(uint32_t dst, bool group);   // the destination to send to the network for a call from the radio
uint32_t talkgroup();                    // 0 = default list
int recentCount();
uint32_t recentTg(int i);
const char* options();                   // the RPTO options string in use

St   state();
const char* stateName();
const char* message();                   // short human text for the screen
const char* targetName();
bool connected();                        // state UP
uint32_t rxPackets();
uint32_t pings();
uint32_t id();                           // the DMR login ID in use (DMR ID + ESSID)
IPAddress hostIp();                      // address of the master (0.0.0.0 if not connected)
const NetCall& lastCall();

}  // namespace dmrnet
