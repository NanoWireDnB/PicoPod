PicoPod - Bluetooth audio for car radios with an iPod interface (Raspberry Pi Pico 2 W)

Files
  PicoPodTool        Install the firmware, save or erase the diagnostic log.
  PicoPod.uf2        Firmware, diagnostic log off (normal use).
  PicoPod-log.uf2    Firmware, diagnostic log on (troubleshooting).
  picotool           Official Raspberry Pi tool, used by PicoPodTool.

Install
  1. Hold the BOOTSEL button on the Pico and plug it into the computer.
  2. Start PicoPodTool and click "Install PicoPod".
  Without the tool: copy PicoPod.uf2 onto the drive "RP2350" that appears in step 1.

Pair a phone
  Select "PicoPod" in the phone's Bluetooth settings. When the Pico's LED blinks fast,
  press BOOTSEL briefly within 25 s to confirm.

Log (for bug reports)
  Install "PicoPod (with log)", use it in the car, then connect the Pico with BOOTSEL held,
  click "Save log..." and attach the .bin file to the GitHub issue.

macOS: the tool is not signed. Right-click PicoPodTool.app > Open. If picotool is blocked:
  xattr -dr com.apple.quarantine <this folder>
Linux: picotool needs USB access to the Pico (udev rule, see the project README), or run with sudo.

Project page, source code and issues: https://github.com/NanoWireDnB/PicoPod
