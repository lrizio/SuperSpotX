SuperSpotX Build Package
========================

SuperSpotX is a digital-voice hotspot (D-STAR, YSF/FCS, DMR, P25, NXDN, M17 - one mode at a time) built from a
Waveshare ESP32-S3-Touch-LCD-5 touch-screen board and an MMDVM_HS_Hat radio modem, with Wi-Fi and a web page.

START HERE: open "SuperSpotX Build Package.pdf". It covers the parts, wiring, building, flashing, first set-up,
use, troubleshooting and the known limitations.

Folder contents
  SuperSpotX Build Package.pdf   how to build one (read this first)
  SuperSpotX User Guide.pdf      how to use it, with pictures of every screen
  source/                        firmware source code (PlatformIO project) - personal details removed
  modem_firmware/                MMDVM_HS v1.6.0 .bin for the single-radio MMDVM_HS_Hat (14.7456 MHz) + notes
  settings_templates/            blank secrets.example.h and dmr_secrets.example.h
  case/                          3D-print files for the case (back.3MF, Frame.3MF) - details to be completed, see PDF section 10
  photos/                        photos of the display board, the MMDVM_HS_HAT rev1.7 modem board and the TF adapter

Quick version (Windows)
  1. Install Python, then in PowerShell:  python -m pip install platformio
  2. Copy source/ to a short path, e.g. C:\SuperSpotX
  3. In source\include: copy secrets.example.h to secrets.h (needed to build), and leave the
     rest as it is. Your callsign, locator, position, DMR ID and DMR network are set on the web page (step 6).
  4. Wire the hat (4 wires, 3.3 V, leave the hat's BOOT0 unconnected) - see the PDF, section 2.
  5. Plug in the board's USB-C and run:  pio run -t upload --upload-port COMn
  6. Join the Wi-Fi, open the web page (default login admin/admin) and, on the System tab, change the login and save
     YOUR callsign, locator and position. Until you do, the unit identifies as N0CALL: do not transmit.
     For DMR, also save your DMR ID and DMR network there. Then set the frequency and link a reflector.

New in v0.1.27: callsign, locator, position and DMR network are set on the web page (System tab); no rebuild needed.

Label: on the web page, System tab, you can type a LABEL for the hotspot. Apps that read the hotspot (ShackDash,
Hotspot Control) show it with the hotspot name; leave it blank and they show the linked reflector. Saving it needs the web login.

Power: the display board takes 7-35 V DC at its VIN terminal (author's statement) - the author runs 12 V DC via Anderson Powerpoles on the case rear, or USB-C. See PDF section 2.1.

Honest status: on the author's unit the modem answers and the screens/web page work; ON-AIR USE OF THIS BOARD HAS
NOT BEEN CONFIRMED. You need an amateur radio licence to transmit. Never publish your secrets.h / dmr_secrets.h.
Licence: GNU GPL version 2, see the LICENSE file. Parts derive from GPL code (G4KLX MMDVM, MMDVM_HS).
