# SuperSpotX wiring (Waveshare ESP32-S3-Touch-LCD-5, Rev 1.2)

The modem connects through the TF card slot, using a microSD breakout or extender adapter. 2026-11-30: an MMDVM_HS_Hat answers and accepts its configuration over this wiring; on-air use on this board is not yet confirmed (checked again 2026-12-04 against `include/config.h` v0.1.13: the pins below are still the ones in the code). It was first seen with firmware v1.5.2; it has since been upgraded to v1.6, and the box reports v1.6.0 (`MMDVM_HS_Hat-v1.6.0 20210919`). The v1.6.0 file for a 14.7456 MHz single-radio hat is in `../SuperSpot4/modem_firmware/` (copy in the build package). Update the modem with the separate MMDVM Programmer project, not with this board.
Pin positions come from the board's V1.2 schematic.

| TF card pin | Signal | ESP32 | MMDVM hat (Raspberry Pi header numbering) |
|---|---|---|---|
| 3 | CMD | IO11 (ESP32 transmits, `PIN_MODEM_TX`) | pin 8 (hat receive input) |
| 7 | D0 | IO13 (ESP32 receives, `PIN_MODEM_RX`) | pin 10 (hat transmit output) |

| Green terminal | Hat |
|---|---|
| VOUT | 3.3 V supply (Pi header pin 1). Measure VOUT first: it must read 3.3 V. |
| GND | Ground (Pi header pin 6) |

Some hats are powered from 5 V (Pi pins 2/4) instead. Check which one your hat needs before connecting.

**Leave the hat's BOOT0 unconnected.** All the TF card lines (CMD, CLK, D0, CS) have 10K pull-ups on the board. BOOT0 on any of them
could start the hat in its bootloader at power-on. For this reason, modem firmware update is switched off in SuperSpotX
(`MODEM_BOOT_WIRES 0` in `include/config.h`).

Logic is 3.3 V only: no level shifter, the ESP32-S3 pins are not 5 V tolerant. Serial 115200 baud. No microSD card is inserted; the CLK and CS lines are unused.

## Notes

- Screen dimming is done in software, with a dark layer over the picture. The board can only switch the backlight on or off.
- One USB-C port: the ESP32-S3's native USB, used for power, flashing and the serial log.
