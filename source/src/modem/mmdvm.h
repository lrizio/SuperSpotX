// MMDVM serial protocol driver (host side) for the MMDVM_HS_Hat (protocol 1). Phase 1: configure for D-STAR + YSF only,
// receive and decode D-STAR headers, count YSF frames. No transmit yet.
// Frame: 0xE0, total length (incl. these 2 bytes and the command), command, payload...
// Layouts taken from g4klx/MMDVMHost Modem.cpp (setConfig1/setFrequency/readStatus) and g4klx/MMDVM_HS SerialPort.cpp.
#pragma once
#include <Arduino.h>

namespace mmdvm {

enum : uint8_t {
  CMD_GET_VERSION = 0x00, CMD_GET_STATUS = 0x01, CMD_SET_CONFIG = 0x02, CMD_SET_MODE = 0x03, CMD_SET_FREQ = 0x04,
  CMD_CAL_DATA = 0x08, CMD_RSSI_DATA = 0x09, CMD_SEND_CWID = 0x0A,
  CMD_DSTAR_HEADER = 0x10, CMD_DSTAR_DATA = 0x11, CMD_DSTAR_LOST = 0x12, CMD_DSTAR_EOT = 0x13,
  CMD_DMR_DATA1 = 0x18, CMD_DMR_LOST1 = 0x19, CMD_DMR_DATA2 = 0x1A, CMD_DMR_LOST2 = 0x1B, CMD_DMR_START = 0x1D, CMD_DMR_ABORT = 0x1E,
  CMD_YSF_DATA = 0x20, CMD_YSF_LOST = 0x21,
  CMD_P25_HDR = 0x30, CMD_P25_LDU = 0x31, CMD_P25_LOST = 0x32,
  CMD_NXDN_DATA = 0x40, CMD_NXDN_LOST = 0x41,
  CMD_M17_LINK_SETUP = 0x45, CMD_M17_STREAM = 0x46, CMD_M17_PACKET = 0x47, CMD_M17_LOST = 0x48, CMD_M17_EOT = 0x49,
  CMD_ACK = 0x70, CMD_NAK = 0x7F,
};
enum : uint8_t { MODE_IDLE = 0, MODE_DSTAR = 1, MODE_DMR = 2, MODE_YSF = 3, MODE_P25 = 4, MODE_NXDN = 5, MODE_M17 = 7 };        // also the modem's state numbers

// RF + modem settings (see DESIGN.md section 4). Defaults come from config.h; later from the saved config.
struct RfConfig {
  uint32_t rxHz = 0, txHz = 0;
  int32_t  rxOffsetHz = 0, txOffsetHz = 0;     // added on the host before SET_FREQ, like MMDVMHost
  uint8_t  powerPct = 50;
  bool     rxInvert = false, txInvert = true, pttInvert = false, ysfLoDev = false;
  bool     dstar = true, ysf = true, dmr = false;          // enabled RF modes (the user wants one at a time: see main.cpp)
  bool     p25 = false, nxdn = false, m17 = false;
  uint8_t  dmrColorCode = 1, dmrTxLevel = 50, dmrDelay = 0;  // DMR simplex (hotspot) settings: colour code 1, slot 2 only
  uint16_t txDelayMs = 100;
  uint8_t  rxLevel = 50, dstarTxLevel = 50, ysfTxLevel = 50, cwIdLevel = 50, p25TxLevel = 50, nxdnTxLevel = 50, m17TxLevel = 50;   // percent
  int8_t   txDc = 0, rxDc = 0;
};

enum class CfgState : uint8_t { IDLE, WAIT_FREQ, WAIT_CFG, DONE, FAILED };

struct Heard {                       // one received D-STAR transmission
  char     my[9] = {0}, sfx[5] = {0}, ur[12] = {0}, rpt1[9] = {0}, rpt2[9] = {0};
  char     raw[42] = {0};            // raw 41-byte header as printable text ('.' for non-printable), for debugging
  uint32_t ms = 0;                   // millis() at the header
  uint16_t frames = 0;               // voice frames received so far
  uint8_t  mode = 0;                 // one of the MODE_* numbers
  char     src[4] = {'R', 'F', 0, 0};   // where the call was heard: "RF" (over the air), "REF" (reflector) or "NET" (DMR network)
  char     via[24] = {0};            // for REF / NET calls: the reflector or network it came from
  uint16_t rssi = 0;                 // raw modem RSSI of the last frame of an RF call (0 = none reported)
  bool     isRf() const { return src[0] == 'R' && src[1] == 'F'; }
};
enum { HEARD_N = 8 };
int rssiDbm(uint16_t raw);               // raw modem RSSI -> dBm (0 raw = no value: returns 0)

struct Info {
  // link
  uint32_t rxBytes = 0, txBytes = 0, frames = 0, junk = 0, acks = 0, naks = 0;
  uint32_t lastRxMs = 0;
  uint32_t statusReqs = 0, statusReps = 0, resyncs = 0;   // link health: status asked / answered, part frames thrown away
  uint32_t gapMaxMs = 0;             // longest time between two modem frames since the last link log line
  bool     gotVersion = false;
  uint8_t  proto = 0;
  char     desc[72] = {0};
  // status (GET_STATUS reply payload, after the command byte)
  bool     gotStatus = false;
  uint8_t  status[24] = {0};
  uint8_t  statusLen = 0;
  uint32_t statusMs = 0;
  // configuration sequence
  CfgState cfg = CfgState::IDLE;
  uint8_t  cfgTries = 0;
  uint8_t  lastNakCmd = 0, lastNakErr = 0;
  uint32_t reconfigs = 0;            // times the modem lost its configuration (reboot) and was re-configured
  // receive activity
  uint32_t dstarHdr = 0, dstarData = 0, dstarEot = 0, dstarLost = 0;
  uint32_t dstarNoise = 0;       // voice-sync locks with no header (false locks on noise); their empty frames are NOT counted in dstarData/dstarLost
  uint32_t ysfData = 0, ysfLost = 0, ysfSync = 0;
  uint32_t dmrData = 0, dmrLost = 0, dmrSlot2 = 0;      // DMR frames from the modem (payload not decoded yet)
  uint32_t p25Data = 0, p25Lost = 0, nxdnData = 0, nxdnLost = 0, m17Data = 0, m17Lost = 0;
  uint32_t rssiMs = 0;               // when rssiRaw was last updated
  uint16_t rssiRaw = 0;              // from RSSI_DATA frames if this build sends them (0 = none seen)
  Heard    heard[HEARD_N];           // newest first
  uint8_t  heardCount = 0;
  uint32_t activityMs = 0;           // millis() of the last RX frame of any mode
  uint8_t  activityMode = 0;
  char     debug[64] = {0};
};

void begin(int rxPin, int txPin, int rstPin, uint32_t baud);
void resetModem();                   // pulse NRST (no effect if the pin is not wired)
void poll();                         // drain the UART and parse frames; call often
void service(uint32_t now);          // configuration state machine (retries, ACK waits, re-configure after a modem reboot)
void requestVersion();
void requestStatus();
uint32_t takeGapMax();               // longest gap between modem frames since the last call
void startConfig();                  // SET_FREQ then SET_CONFIG, each waiting for the modem's ACK
void clearInfo();                    // forget version/status/config state (after a reset)
void clearCounters();
void pushHeardNet(uint8_t mode, const char* call, const char* sfx, const char* to, const char* via, const char* tag);   // a call heard from a reflector / network
void updateHeardNet(uint16_t frames);   // frame count of the call in progress (only if the newest entry is a REF / NET one)
void pushHeardRf(uint8_t mode, const char* call, const char* to);   // a P25 / NXDN / M17 call heard over the air
void updateHeardRf(uint8_t mode, uint16_t frames);
bool modeSupported(int sel);         // can the hat's firmware do this mode? (M17 needs MMDVM_HS 1.6 or newer; unknown = yes)
bool sendFrame(uint8_t cmd, const uint8_t* data, int len);   // a P25 / NXDN / M17 frame to transmit: data[0] = flag byte (0), then the frame
uint8_t p25Space();
uint8_t nxdnSpace();
uint8_t m17Space();
void ysfSweep();                     // arm the YSF receive-offset sweep: starts on the next YSF frame, 9 steps of 5 s; the user keys a long C4FM transmission                // zero the receive counters and heard list
void dmrDump();                      // print the raw frames captured from the latest DMR transmission (first 16 + last 8) and the control-byte histogram
RfConfig& config();
const Info& info();

// D-STAR transmit (used only by the echo module). Header = 41 bytes incl. CRC, data = 12 bytes. The modem never ACKs these;
// it only NAKs on error. Space comes from GET_STATUS.
bool sendDStarHeader(const uint8_t* h41);
bool sendDStarData(const uint8_t* d12);
void sendDStarEot();
bool sendYsfData(const uint8_t* f120);   // one 120-byte YSF frame (sync + FICH + payload)
bool sendDmrData(const uint8_t* b33);    // one 33-byte DMR burst to transmit (the modem keys while frames are queued)
uint8_t dmrSpace();                      // free DMR buffer frames from the last status reply
uint8_t ysfSpace();                      // free YSF buffer frames from the last status reply
void setMode(uint8_t mode);          // SET_MODE (ACKed): MODE_IDLE returns the modem to idle after a transmission
uint8_t dstarSpace();                // free D-STAR buffer units from the last status reply
uint32_t statusSeq();                // increments on every GET_STATUS reply

// Decoded views of the status reply
uint8_t statusModes();               // enabled-mode bit mask (0x01 D-STAR, 0x04 YSF ...)
uint8_t statusState();               // 0 idle, 1 D-STAR, 3 YSF, 92-101 calibration
uint8_t statusFlags();               // 0x01 tx, 0x04 rx overflow, 0x08 tx overflow
const char* stateName(uint8_t s);

}  // namespace mmdvm
