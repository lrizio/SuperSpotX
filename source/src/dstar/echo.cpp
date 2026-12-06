#include "echo.h"
#include "../modem/mmdvm.h"
#include <esp_heap_caps.h>
#include "logtee.h"            // LAST include: from here on Serial is the logging tee (browser log viewer)

namespace echo {

static const int MAX_FRAMES = 700;               // 14 s of voice at 50 frames/s
static const uint32_t ARM_TIMEOUT_MS = 600000UL; // auto-disarm after 10 minutes
static const uint32_t TX_MAX_MS = 20000UL;       // hard cap on one transmission
static const uint32_t ECHO_DELAY_MS = 600;       // wait after the user's end of transmission before replying

static uint8_t recHdr[41];
static uint8_t (*recData)[12] = nullptr;          // 700 frames x 12 bytes = 8.4 KB: kept in PSRAM, internal RAM is scarce
static void ensureRec() {
  if (!recData) { recData = (uint8_t(*)[12])heap_caps_malloc(MAX_FRAMES * 12, MALLOC_CAP_SPIRAM); if (!recData) recData = (uint8_t(*)[12])malloc(MAX_FRAMES * 12); }
}
static int  recCount = 0;
static bool recActive = false, recValid = false, echoReq = false, recEnded = false;

static int  crcSt = 0;                           // 0 unverified, 1 matched, -1 mismatch
static int  crcOrder = 0;                        // 1 = low byte first, 2 = high byte first (whichever matched a real header)

static bool     isArmed = false;
static uint32_t armedAt = 0;

enum class St : uint8_t { IDLE, WAIT, TX, TAIL };
static St       st = St::IDLE;
static uint32_t txAt = 0, waitSince = 0, txStart = 0, tailStart = 0, lastSeq = 0;
static int      sent = 0, space = 0;
static uint32_t nak0 = 0;

// D-STAR header CRC: CRC-16/CCITT as used by X.25 (reflected, init 0xFFFF, final complement) over the first 39 bytes.
static uint16_t crc16(const uint8_t* p, int n) {
  uint16_t crc = 0xFFFF;
  for (int i = 0; i < n; i++) {
    crc ^= p[i];
    for (int b = 0; b < 8; b++) crc = (crc & 1) ? (crc >> 1) ^ 0x8408 : (crc >> 1);
  }
  return (uint16_t)~crc;
}

static void verifyCrc(const uint8_t* h) {
  uint16_t c = crc16(h, 39);
  uint16_t le = h[39] | (h[40] << 8), be = h[40] | (h[39] << 8);
  if (c == le)      { if (crcSt != 1) Serial.printf("[echo] header CRC verified (low byte first): calc=%04X\n", c); crcSt = 1; crcOrder = 1; }
  else if (c == be) { if (crcSt != 1) Serial.printf("[echo] header CRC verified (high byte first): calc=%04X\n", c); crcSt = 1; crcOrder = 2; }
  else {
    Serial.printf("[echo] header CRC MISMATCH: calc=%04X rx bytes[39..40]=%02X %02X\n", c, h[39], h[40]);
    if (crcSt != 1) crcSt = -1;                 // never un-verify once a header has matched
  }
}

void debugPrint() {
  Serial.printf("[echo] state=%s armed=%d crc=%d recorded=%d recActive=%d echoReq=%d sent=%d/%d | modem state=%s flags=%02X space=%u\n",
                stateName(), isArmed, crcSt, recCount, recActive, echoReq, sent, recCount,
                mmdvm::stateName(mmdvm::statusState()), mmdvm::statusFlags(), mmdvm::dstarSpace());
}

void arm(bool on) {
  isArmed = on;
  armedAt = millis();
  Serial.printf("[echo] transmit %s\n", on ? "ARMED (echo/replay replies only, auto-disarm in 10 min)" : "DISARMED");
  if (!on && st != St::IDLE) { st = St::IDLE; mmdvm::sendDStarEot(); Serial.println("[echo] disarmed: transmission cancelled"); }
}
bool armed() { return isArmed; }
uint32_t armRemainingS() { return isArmed ? (ARM_TIMEOUT_MS - (millis() - armedAt)) / 1000 : 0; }
bool busy() { return st != St::IDLE; }
int txSent() { return sent; }
int txTotal() { return recCount; }
int recorded() { return recValid ? recCount : 0; }
int crcState() { return crcSt; }
const char* stateName() {
  switch (st) { case St::WAIT: return "waiting"; case St::TX: return "TX"; case St::TAIL: return "tail"; default: return recActive ? "recording" : "idle"; }
}

void onHeader(const uint8_t* h) {
  ensureRec();
  memcpy(recHdr, h, 41);
  recCount = 0; recActive = true; recValid = false; recEnded = false;
  echoReq = (memcmp(h + 19, "       E", 8) == 0);          // UR = 7 spaces + 'E'
  verifyCrc(h);
  if (echoReq) Serial.println("[echo] echo requested (UR = '       E')");
}

void onData(const uint8_t* d) {
  if (recActive && recData && recCount < MAX_FRAMES) memcpy(recData[recCount++], d, 12);
}

static void finishRecording(bool clean) {
  if (!recActive) return;
  recActive = false;
  recValid = recCount > 0;
  recEnded = clean;
  Serial.printf("[echo] recorded %d voice frames (%s)\n", recCount, clean ? "clean end" : "lost signal");
  if (echoReq && clean && recValid) {
    if (!isArmed) Serial.println("[echo] transmit not armed: no echo sent");
    else { st = St::WAIT; txAt = millis() + ECHO_DELAY_MS; waitSince = millis(); }
  }
}
void onEot()  { finishRecording(true); }
void onLost() { finishRecording(false); }

bool replayLast() {
  if (!isArmed)        { Serial.println("[echo] replay refused: transmit not armed"); return false; }
  if (!recValid)       { Serial.println("[echo] replay refused: nothing recorded"); return false; }
  if (crcSt != 1)      { Serial.println("[echo] replay refused: header CRC not verified yet"); return false; }
  if (st != St::IDLE)  { Serial.println("[echo] replay refused: busy"); return false; }
  st = St::WAIT; txAt = millis() + 300; waitSince = millis();
  return true;
}

// Build the reply header: like the acknowledgement burst of the user's other hotspot (RPT1 = gateway, RPT2 = module),
// UR = the caller, MY = the caller with suffix ECHO.
static void buildTxHeader(uint8_t* tx) {
  memset(tx, 0, 41);
  memcpy(tx + 3,  recHdr + 11, 8);              // RPT2 <- received RPT1 (the module)
  memcpy(tx + 11, recHdr + 3,  8);              // RPT1 <- received RPT2 (the gateway)
  memcpy(tx + 19, recHdr + 27, 8);              // UR   <- caller (received MY)
  memcpy(tx + 27, recHdr + 27, 8);              // MY   <- caller
  memcpy(tx + 35, "ECHO", 4);
  uint16_t c = crc16(tx, 39);
  if (crcOrder == 2) { tx[39] = c >> 8; tx[40] = c & 0xFF; } else { tx[39] = c & 0xFF; tx[40] = c >> 8; }
}

static void abortTx(const char* why) {
  Serial.printf("[echo] TX aborted: %s\n", why);
  mmdvm::sendDStarEot();
  st = St::IDLE;
}

void service(uint32_t now) {
  if (isArmed && now - armedAt > ARM_TIMEOUT_MS) { isArmed = false; Serial.println("[echo] auto-disarmed after 10 min"); }

  const mmdvm::Info& m = mmdvm::info();
  switch (st) {
    case St::WAIT:
      if ((int32_t)(now - txAt) < 0) break;
      if (!isArmed) { st = St::IDLE; break; }
      if (crcSt != 1) { st = St::IDLE; Serial.println("[echo] not transmitting: header CRC never verified"); break; }
      // Busy = the modem is transmitting, or still receiving. NOT "state != idle": after a transmission the modem stays in
      // its D-STAR state until the host sets idle (see mmdvm::service), and that must not block the next echo.
      if ((mmdvm::statusFlags() & 1) || (now - m.activityMs) < 400) {
        if (now - waitSince > 5000) { st = St::IDLE; Serial.println("[echo] gave up: modem stayed busy"); }
        break;
      }
      {
        uint8_t tx[41];
        buildTxHeader(tx);
        nak0 = m.naks;
        mmdvm::sendDStarHeader(tx);
        int rep = mmdvm::dstarSpace();
        space = rep > 4 ? rep - 4 : 0;
        sent = 0; txStart = now; lastSeq = mmdvm::statusSeq(); st = St::TX;
        Serial.printf("[echo] TX header sent (%d frames to send, modem space %d)\n", recCount, rep);
      }
      break;

    case St::TX: {
      if (!isArmed) { abortTx("disarmed"); break; }
      if (now - txStart > TX_MAX_MS) { abortTx("20 s cap"); break; }
      if (m.naks != nak0 && (m.lastNakCmd == 0x10 || m.lastNakCmd == 0x11)) { abortTx("modem NAK"); break; }
      if (mmdvm::statusSeq() != lastSeq) { lastSeq = mmdvm::statusSeq(); space = mmdvm::dstarSpace(); }
      while (space > 4 && sent < recCount) { mmdvm::sendDStarData(recData[sent]); sent++; space--; }
      if (sent >= recCount) { mmdvm::sendDStarEot(); st = St::TAIL; tailStart = now; Serial.printf("[echo] all %d frames queued, EOT sent\n", sent); }
      break;
    }

    case St::TAIL:
      if (now - tailStart > 800 && !(mmdvm::statusFlags() & 1)) { st = St::IDLE; Serial.println("[echo] done"); }
      else if (now - tailStart > 6000) { st = St::IDLE; Serial.println("[echo] done (tail timeout)"); }
      break;

    default: break;
  }
}

}  // namespace echo
