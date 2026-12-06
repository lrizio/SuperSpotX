// The modem's STM32 ROM bootloader (AN3155): serial 'Q' = test, 'R' = backup, 'G' = check / write a firmware file. See boottest.h.
// 'Q' and 'R' only read. Erase (43) and Write Memory (31) are used only by writeOnce(). No protection command exists here.
#include "boottest.h"
#include "mmdvm.h"
#include "config.h"
#include <esp_task_wdt.h>
#include "logtee.h"            // LAST include: from here on Serial is the logging tee (browser log viewer)

namespace boottest {

static HardwareSerial& S = Serial1;          // the modem UART (same port as mmdvm.cpp; the main loop is blocked while we use it)
static const uint8_t ACK = 0x79, NACK = 0x1F;

static void openUart(uint32_t config) {
  S.end();
  S.setRxBufferSize(4096);
  S.begin(MODEM_BAUD, config, PIN_MODEM_RX, PIN_MODEM_TX);
}
static void drain() { while (S.available()) S.read(); }
static int readByte(uint32_t timeoutMs = 300) {
  const uint32_t t0 = millis();
  while (millis() - t0 < timeoutMs) { if (S.available()) return S.read(); delay(1); }
  return -1;
}

// NRST is only ever pulled low or released (open drain): never driven high.
static void resetHold() { digitalWrite(PIN_MODEM_NRST, LOW); pinMode(PIN_MODEM_NRST, OUTPUT_OPEN_DRAIN); }
static void resetRelease() { pinMode(PIN_MODEM_NRST, INPUT); }
static void boot0(bool high) { digitalWrite(PIN_MODEM_BOOT0, high ? HIGH : LOW); pinMode(PIN_MODEM_BOOT0, OUTPUT); }

// While reset is held a working reset wire silences the modem. Returns the number of bytes that answered a GET_VERSION anyway.
static int answersWhileInReset() {
  openUart(SERIAL_8N1);
  resetHold();
  delay(100);
  drain();
  const uint8_t getVersion[3] = { 0xE0, 3, mmdvm::CMD_GET_VERSION };
  S.write(getVersion, 3);
  int n = 0;
  while (readByte(250) >= 0 && n < 200) n++;
  resetRelease();
  return n;
}

static bool command(uint8_t c) {
  const uint8_t f[2] = { c, (uint8_t)~c };
  drain();
  S.write(f, 2);
  return readByte() == ACK;
}

static bool enterBootloader() {
  for (int attempt = 1; attempt <= 3; attempt++) {
    esp_task_wdt_reset();
    openUart(SERIAL_8E1);                    // the ROM bootloader uses even parity
    boot0(true);
    resetHold(); delay(50); resetRelease();
    delay(200);
    drain();
    S.write((uint8_t)0x7F);                  // autobaud byte
    const int r = readByte(500);
    Serial.printf("[boot] attempt %d: sync reply %s", attempt, r < 0 ? "none" : "");
    if (r >= 0) Serial.printf("0x%02X", r);
    Serial.println();
    if (r == ACK || r == NACK) return true;
  }
  return false;
}

// Get ID / Get: ACK, N, then N+1 bytes, ACK
static int readCounted(uint8_t cmd, uint8_t* out, int maxLen) {
  if (!command(cmd)) return -1;
  const int n = readByte();
  if (n < 0 || n + 1 > maxLen) return -1;
  for (int i = 0; i <= n; i++) { const int b = readByte(); if (b < 0) return -1; out[i] = (uint8_t)b; }
  return readByte() == ACK ? n + 1 : -1;
}

static void queryChip() {
  uint8_t b[32];
  int n = readCounted(0x00, b, sizeof b);
  if (n > 0) {
    Serial.printf("[boot] bootloader version %u.%u, commands:", b[0] >> 4, b[0] & 15);
    for (int i = 1; i < n; i++) Serial.printf(" %02X", b[i]);
    Serial.println();
  } else Serial.println("[boot] Get command failed");

  n = readCounted(0x02, b, sizeof b);
  if (n == 2) {
    const uint16_t pid = (uint16_t)((b[0] << 8) | b[1]);
    Serial.printf("[boot] chip ID 0x%03X%s\n", pid, pid == 0x410 ? " (STM32F103 medium density, as expected)" : " (NOT the expected 0x410)");
  } else Serial.println("[boot] Get ID command failed");

  if (command(0x01)) {
    const int v = readByte(), o1 = readByte(), o2 = readByte();
    if (readByte() == ACK) Serial.printf("[boot] Get Version reply: %02X, option bytes %02X %02X\n", v & 0xFF, o1 & 0xFF, o2 & 0xFF);
    else Serial.println("[boot] Get Version reply incomplete");
  } else Serial.println("[boot] Get Version command failed");

  // Read protection: with it on, the bootloader refuses Read Memory. Reads the first 8 bytes of flash (stack pointer, reset vector).
  drain();
  const uint8_t rd[2] = { 0x11, 0xEE };
  S.write(rd, 2);
  const int r = readByte();
  if (r == NACK) { Serial.println("[boot] read protection: ON (the current firmware cannot be backed up)"); return; }
  if (r != ACK) { Serial.println("[boot] read protection: unknown (no reply to Read Memory)"); return; }
  const uint8_t addr[5] = { 0x08, 0x00, 0x00, 0x00, 0x08 };    // address 0x08000000 + XOR checksum
  S.write(addr, 5);
  if (readByte() != ACK) { Serial.println("[boot] read protection: unknown (address refused)"); return; }
  const uint8_t cnt[2] = { 0x07, 0xF8 };                       // 8 bytes
  S.write(cnt, 2);
  if (readByte() != ACK) { Serial.println("[boot] read protection: unknown (length refused)"); return; }
  uint32_t w[2] = { 0, 0 };
  for (int i = 0; i < 8; i++) { const int x = readByte(); if (x < 0) { Serial.println("[boot] flash read cut short"); return; } w[i / 4] |= (uint32_t)x << (8 * (i % 4)); }
  Serial.println("[boot] read protection: off (the current firmware can be read)");
  Serial.printf("[boot] flash starts: stack 0x%08lX, reset vector 0x%08lX\n", (unsigned long)w[0], (unsigned long)w[1]);
}

static void restartNormal();

// Read Memory (11): address + XOR checksum, then count-1 + complement. len is 1..256.
static bool readMem(uint32_t addr, uint8_t* out, int len) {
  if (!command(0x11)) return false;
  uint8_t a[5] = { (uint8_t)(addr >> 24), (uint8_t)(addr >> 16), (uint8_t)(addr >> 8), (uint8_t)addr, 0 };
  a[4] = a[0] ^ a[1] ^ a[2] ^ a[3];
  S.write(a, 5);
  if (readByte() != ACK) return false;
  const uint8_t c[2] = { (uint8_t)(len - 1), (uint8_t)~(len - 1) };
  S.write(c, 2);
  if (readByte() != ACK) return false;
  for (int i = 0; i < len; i++) { const int x = readByte(); if (x < 0) return false; out[i] = (uint8_t)x; }
  return true;
}

// Sends a block to the PC as hex lines. LogOut.raw keeps them out of the browser log.
static void sendHex(const char* tag, const uint8_t* d, uint32_t len) {
  Serial.flush();
  Serial.raw(true);
  for (uint32_t o = 0; o < len; o += 64) {
    esp_task_wdt_reset();
    char line[160];
    int n = snprintf(line, sizeof line, "%s %06lX ", tag, (unsigned long)o);
    for (uint32_t i = o; i < o + 64 && i < len; i++) n += snprintf(line + n, sizeof line - n, "%02X", d[i]);
    line[n++] = '\n';
    Serial.write((const uint8_t*)line, n);
  }
  Serial.flush();
  Serial.raw(false);
}

void dump() {
  if (!MODEM_BOOT_WIRES) { Serial.println("[boot] not available on this board: the hat BOOT0 and reset wires are not connected"); return; }
  static const uint32_t MAX_FLASH = 128 * 1024;
  uint8_t* image = (uint8_t*)ps_malloc(MAX_FLASH);
  if (!image) { Serial.println("[dump] FAILED: out of memory"); return; }
  Serial.println("[dump] READ-ONLY firmware backup. Nothing is erased or written.");
  esp_task_wdt_reset();
  boot0(false);
  if (!enterBootloader()) Serial.println("[dump] FAILED: no bootloader");
  else {
    uint8_t info[16];
    if (readMem(0x1FFFF7E0, info, 2)) Serial.printf("[dump] chip reports %u KB of flash\n", (unsigned)(info[0] | (info[1] << 8)));
    else Serial.println("[dump] flash size register not readable");
    const bool haveOpt = readMem(0x1FFFF800, info, 16);
    uint32_t got = 0;
    while (got < MAX_FLASH) {                  // stops early if the chip refuses an address (end of flash)
      esp_task_wdt_reset();
      if (!readMem(0x08000000 + got, image + got, 256)) break;
      got += 256;
    }
    Serial.printf("[dump] read %lu bytes of flash\n", (unsigned long)got);
    if (haveOpt) sendHex("OPT", info, 16);
    sendHex("FW", image, got);
    uint32_t crc = 0xFFFFFFFFu;                // standard CRC-32 (as zlib), so the PC can check the transfer
    for (uint32_t i = 0; i < got; i++) { crc ^= image[i]; for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u))); }
    Serial.printf("[dump] END bytes=%lu crc32=%08lX\n", (unsigned long)got, (unsigned long)~crc);
  }
  free(image);
  restartNormal();
}

// ── writing ──
static uint32_t crc32of(const uint8_t* d, uint32_t len) {      // standard CRC-32 (as zlib)
  uint32_t crc = 0xFFFFFFFFu;
  for (uint32_t i = 0; i < len; i++) { crc ^= d[i]; for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u))); }
  return ~crc;
}
static bool contains(const uint8_t* d, uint32_t len, const char* text) {
  const uint32_t n = strlen(text);
  for (uint32_t i = 0; i + n <= len; i++) if (!memcmp(d + i, text, n)) return true;
  return false;
}
static uint32_t word32(const uint8_t* p) { return p[0] | (p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

// Is this file a firmware for THIS modem (single-radio MMDVM_HS_Hat, 14.7456 MHz, no USB bootloader)? Returns nullptr if yes.
const char* checkImage(const uint8_t* d, uint32_t len) {
  if (len < 16 * 1024 || len > 64 * 1024) return "size must be 16 to 64 KB";
  const uint32_t sp = word32(d);
  if (sp < 0x20000400u || sp > 0x20005000u || (sp & 3)) return "not STM32F103 firmware (bad stack pointer)";
  for (int v = 1; v <= 3; v++) {                          // reset, NMI, HardFault handlers
    const uint32_t a = word32(d + 4 * v);
    if (!(a & 1) || a < 0x08000000u || a >= 0x08000000u + len) return "not built to run from address 0x08000000";
  }
  if (!contains(d, len, "MMDVM_HS_Hat-")) return "not firmware for the single-radio MMDVM_HS_Hat";
  if (!contains(d, len, "14.7456MHz")) return "not built for a 14.7456 MHz crystal";
  if (!contains(d, len, "ADF7021")) return "not ADF7021 firmware";
  return nullptr;
}

// Write Memory (31): address, then count-1, data and the XOR of all of those. len is a multiple of 4, up to 256.
static bool writeMem(uint32_t addr, const uint8_t* d, int len) {
  if (!command(0x31)) return false;
  uint8_t a[5] = { (uint8_t)(addr >> 24), (uint8_t)(addr >> 16), (uint8_t)(addr >> 8), (uint8_t)addr, 0 };
  a[4] = a[0] ^ a[1] ^ a[2] ^ a[3];
  S.write(a, 5);
  if (readByte() != ACK) return false;
  uint8_t f[258];
  f[0] = (uint8_t)(len - 1);
  uint8_t x = f[0];
  for (int i = 0; i < len; i++) { f[1 + i] = d[i]; x ^= d[i]; }
  f[1 + len] = x;
  S.write(f, len + 2);
  return readByte(1000) == ACK;
}

// One complete attempt, inside the bootloader. img is padded with FF to a multiple of 256.
static bool writeOnce(const uint8_t* img, uint32_t len) {
  uint8_t b[256];
  if (!enterBootloader()) { Serial.println("[flash] no bootloader"); return false; }
  if (readCounted(0x02, b, sizeof b) != 2 || b[0] != 0x04 || b[1] != 0x10) { Serial.println("[flash] wrong or unreadable chip ID: not touching it"); return false; }
  if (!readMem(0x1FFFF7E0, b, 2) || (uint32_t)(b[0] | (b[1] << 8)) * 1024 < len) { Serial.println("[flash] flash too small or size unreadable: not touching it"); return false; }
  if (!readMem(0x08000000, b, 4)) { Serial.println("[flash] flash is read protected or unreadable: not touching it"); return false; }

  Serial.println("[flash] erasing ...");
  if (!command(0x43)) { Serial.println("[flash] erase refused"); return false; }
  const uint8_t all[2] = { 0xFF, 0x00 };                   // erase the whole main flash (option bytes are not affected)
  S.write(all, 2);
  esp_task_wdt_reset();
  if (readByte(15000) != ACK) { Serial.println("[flash] erase not confirmed"); return false; }

  Serial.printf("[flash] writing %lu bytes ...\n", (unsigned long)len);
  // The first block (the start-up vectors) goes last, so a half-written modem cannot run half a firmware.
  for (uint32_t o = 256; o < len; o += 256) {
    esp_task_wdt_reset();
    if (!writeMem(0x08000000 + o, img + o, 256)) { Serial.printf("[flash] write failed at 0x%05lX\n", (unsigned long)o); return false; }
  }
  if (!writeMem(0x08000000, img, 256)) { Serial.println("[flash] write failed at 0x00000"); return false; }

  Serial.println("[flash] verifying ...");
  for (uint32_t o = 0; o < len; o += 256) {
    esp_task_wdt_reset();
    if (!readMem(0x08000000 + o, b, 256) || memcmp(b, img + o, 256)) { Serial.printf("[flash] verify failed at 0x%05lX\n", (unsigned long)o); return false; }
  }
  return true;
}

bool flashImage(const uint8_t* d, uint32_t len) {
  if (!MODEM_BOOT_WIRES) { Serial.println("[boot] not available on this board: the hat BOOT0 and reset wires are not connected"); return false; }
  const char* why = checkImage(d, len);
  if (why) { Serial.printf("[flash] file rejected: %s\n", why); return false; }
  const uint32_t padded = (len + 255) & ~255u;
  uint8_t* img = (uint8_t*)ps_malloc(padded);
  if (!img) { Serial.println("[flash] FAILED: out of memory"); return false; }
  memset(img, 0xFF, padded);
  memcpy(img, d, len);
  boot0(false);
  bool good = false;
  for (int attempt = 1; attempt <= 2 && !good; attempt++) {
    if (attempt > 1) Serial.println("[flash] trying once more");
    good = writeOnce(img, padded);
  }
  free(img);
  Serial.println(good ? "[flash] DONE: written and verified" : "[flash] FAILED: the modem may not run until a later write succeeds");
  restartNormal();
  return good;
}

// Serial 'G <size> <crc32 hex> CHECK|FLASH': take a file from the PC (256-byte blocks, each answered with '.'), verify the
// transfer, check that it suits this modem, and (FLASH only) write it.
void receive(const char* args) {
  unsigned long len = 0, crc = 0; char what[8] = "";
  if (sscanf(args, "%lu %lx %7s", &len, &crc, what) != 3 || len < 1 || len > 256 * 1024 || (strcmp(what, "CHECK") && strcmp(what, "FLASH"))) {
    Serial.println("[flash] usage: G <size> <crc32> CHECK|FLASH"); return;
  }
  uint8_t* d = (uint8_t*)ps_malloc(len);
  if (!d) { Serial.println("[flash] FAILED: out of memory"); return; }
  while (Serial.available()) Serial.read();
  Serial.println("[flash] READY");
  uint32_t got = 0, last = millis();
  while (got < len) {
    esp_task_wdt_reset();
    if (Serial.available()) {
      d[got++] = (uint8_t)Serial.read(); last = millis();
      if (got % 256 == 0 || got == len) { Serial.raw(true); Serial.write((uint8_t)'.'); Serial.raw(false); }
    } else if (millis() - last > 3000) break;
    else delay(1);
  }
  Serial.println();
  if (got != len || crc32of(d, len) != (uint32_t)crc) Serial.println("[flash] transfer failed (short or bad checksum): nothing done");
  else {
    const char* why = checkImage(d, len);
    if (why) Serial.printf("[flash] file rejected: %s\n", why);
    else if (!strcmp(what, "CHECK")) Serial.println("[flash] CHECK: file accepted, nothing written");
    else flashImage(d, len);
  }
  free(d);
}

void run() {
  if (!MODEM_BOOT_WIRES) { Serial.println("[boot] not available on this board: the hat BOOT0 and reset wires are not connected"); return; }
  Serial.printf("[boot] READ-ONLY bootloader test: BOOT0 = GPIO%d, NRST = GPIO%d. Nothing is erased or written.\n", PIN_MODEM_BOOT0, PIN_MODEM_NRST);
  esp_task_wdt_reset();
  boot0(false);
  const int heard = answersWhileInReset();
  if (heard) Serial.printf("[boot] reset wire: NOT working (%d bytes from the modem while reset was held)\n", heard);
  else Serial.println("[boot] reset wire: modem silent while reset was held");
  delay(500);

  const bool in = enterBootloader();
  if (in) { Serial.println("[boot] bootloader answered"); queryChip(); }
  else Serial.println("[boot] FAILED: no bootloader. Check BOOT0 (header pin 38) and reset (header pin 40); they may be swapped.");

  restartNormal();
}

// Back to normal: BOOT0 low, reset, release both pins, restore the modem UART and configure it again.
static void restartNormal() {
  boot0(false);
  delay(20);
  resetHold(); delay(50); resetRelease();
  delay(50);
  pinMode(PIN_MODEM_BOOT0, INPUT_PULLDOWN);
  openUart(SERIAL_8N1);
  esp_task_wdt_reset();
  delay(800);
  drain();
  mmdvm::clearInfo();
  mmdvm::requestVersion();
  mmdvm::startConfig();
  Serial.println("[boot] modem restarted in normal mode: look for '[modem] version' and 'configured' below");
}

}  // namespace boottest
