# MMDVM_HS v1.6.0 build for the single-radio MMDVM_HS_Hat (14.7456 MHz)

Built 2026-11-28. Written to the SuperSpot4 (DMRLocal) modem from its web page the same day; it reports v1.6.0. On-air tests, M17 included, not yet confirmed.

- File: `MMDVM_HS_Hat_v1.6.0_14.7456MHz_183a03f.bin` (54,668 bytes, starts at 0x08000000)
- SHA-256: `8abe0bea0d6f86b80571306b27e9d55189eb44868f9db89820ecfc7749d1c8a9`
- Version text: `MMDVM_HS_Hat-v1.6.0 20210919 14.7456MHz ADF7021 FW by CA6JAU GitID #183a03f` (the date text is old in the source)
- Source: https://github.com/juribeparada/MMDVM_HS commit `183a03ff036fff4e4bd7db88d4fa1a62833e5ddb` (2026-11-23), with its
  `STM32F10X_Lib` submodule (`1debc230`). Only change: `configs/MMDVM_HS_Hat.h` copied over `Config.h`. GPL v2.
- Rebuild: the source is not stored in this repository. In Git Bash, from this folder:
  `git clone https://github.com/juribeparada/MMDVM_HS.git MMDVM_HS`, then
  `git -C MMDVM_HS checkout 183a03ff036fff4e4bd7db88d4fa1a62833e5ddb`, then
  `git -C MMDVM_HS submodule update --init`, then `sh build.sh`. The result is `MMDVM_HS/bin/mmdvm_f1.bin`.
  `build.sh` uses the Arduino IDE's arm-none-eabi-gcc 7-2017q4 (its path is set near the top). On 2026-11-28 a second build
  of the same source gave an identical file. The clone steps themselves have not been re-run from this folder.
- To install: SuperSpot4 web page, System tab, Modem firmware. To go back, write the v1.5.2 backup in
  `../modem_backup` (the `_flash.bin` file).


---
Note for SuperSpotX builders: the two lines above about the SuperSpot4 web page and `../modem_backup` come from the author's other project and do not apply here. SuperSpotX cannot write modem firmware (no BOOT0 wire). Use an external programmer such as the author's MMDVM Programmer; see the Build Package PDF, section 5. `build.sh` was not copied (it contains the author's PC paths); the rebuild recipe is above.
