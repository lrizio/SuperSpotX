// SuperSpotX pin map and constants: Waveshare ESP32-S3-Touch-LCD-5 + MMDVM hat. See WIRING.md.
#pragma once

#define FW_VERSION      "0.1.27"          // SuperSpotX: shown on screen; bump on every change

// Modem UART on the TF card slot (no SD card is used). 3.3 V logic, no level shifter.
#ifdef BOARD_VIEWE50
// VIEWE UEDX80480050E-WB-B: modem on free GPIOs 17 (TX) and 18 (RX).
#define PIN_MODEM_TX    17
#define PIN_MODEM_RX    18
#else
#define PIN_MODEM_TX    11               // ESP32 TX  (TF CMD) -> hat pin 8 (the hat's RX input)
#define PIN_MODEM_RX    13               // ESP32 RX  (TF D0)  <- hat pin 10 (the hat's TX output)
#endif
#define PIN_MODEM_RST   -1               // not wired
#define MODEM_BAUD      115200
// Modem firmware update needs BOOT0 and reset wires, which this board does not have: every TF card line has a 10K pull-UP, so BOOT0
// on one of them could start the hat in its bootloader at power-on. Leave the hat's BOOT0 unconnected.
#define MODEM_BOOT_WIRES 0
#define PIN_MODEM_BOOT0 -1
#define PIN_MODEM_NRST  -1

// RF defaults (changeable later on the touch screen or web page): simplex, RX/TX level 50,
// TXInvert=1, TXDelay 100 ms. Defaults only: the frequency can be changed on the touch screen or web page. Choose a frequency you are licensed and allowed to use.
#define RF_RX_HZ        434900000UL
#define RF_TX_HZ        434900000UL
#define RF_POWER_PCT    50               // default transmit power, percent; changeable on the Radio page
#define DSTAR_MODULE    'D'

// ===== YOUR STATION: set it on the web page (System tab) after flashing. It is saved on the unit; no rebuild is needed. =====
// The values below are only the defaults used until you save your own there. You may leave them as they are, but do not transmit as N0CALL.
// Your DMR ID (7 digits, from radioid.net) and callsign. Used as the callsign on every mode, and only calls from this DMR ID are forwarded to the DMR network.
#define DMR_OWN_ID      1234567UL        // default DMR ID (7 digits)
#define DMR_OWN_CALL    "N0CALL"         // default callsign (up to 7 characters is used on D-STAR)

// Station details sent to a DMR network in the login configuration.
#define DMR_LATITUDE    (0.0)            // decimal degrees, south and west negative
#define DMR_LONGITUDE   (0.0)
#define DMR_LOCATION    "Your town, grid"
#define DMR_DESCRIPTION "Your country"
#define DMR_URL         "https://www.qrz.com/db/N0CALL"
#define FCS_LOCATOR     "AA00AA"         // default Maidenhead locator, sent to FCS reflectors
