# Third-party code and licenses

The MIT license in `LICENSE` covers the code of this project. The following parts come from or are
based on other projects and keep their own licenses.

| Part | Source | License |
|---|---|---|
| Pico SDK 2.3.1 (not included, used for building) | [raspberrypi/pico-sdk](https://github.com/raspberrypi/pico-sdk) | BSD-3-Clause |
| TinyUSB (via Pico SDK) | [hathach/tinyusb](https://github.com/hathach/tinyusb) | MIT |
| BTstack (via Pico SDK) | [bluekitchen/btstack](https://github.com/bluekitchen/btstack) | BlueKitchen license; free for use on Raspberry Pi RP2040/RP2350 hardware under the Raspberry Pi license, see `pico-sdk/src/rp2_common/pico_btstack/LICENSE.RP` |
| cyw43-driver (via Pico SDK) | [georgerobotics/cyw43-driver](https://github.com/georgerobotics/cyw43-driver) | free for use with Raspberry Pi RP-series chips, see its `LICENSE.RP` |
| lwIP (via Pico SDK, `picopod_diag` only) | [lwip-tcpip/lwip](https://savannah.nongnu.org/projects/lwip/) | BSD-3-Clause |
| `firmware/third_party/dhcpserver` | MicroPython, via [pico-examples](https://github.com/raspberrypi/pico-examples) | MIT, see the file's `LICENSE` |
| `firmware/src/bt/bt_audio.c`, `bt_player.c`: A2DP sink / AVRCP controller usage | BTstack `example/a2dp_sink_demo.c` | BTstack license (see above) |
| `firmware/src/bt/bt_flash_bank.c` | Pico SDK `pico_btstack/btstack_flash_bank.c` | BSD-3-Clause |
| `firmware/apps/picopod/btstack_config.h` | pico-examples `bluetooth/config` | BSD-3-Clause |
| USB descriptors, HID report layout | [oandrew/ipod-gadget](https://github.com/oandrew/ipod-gadget) | MIT |
| iAP framing, transactions, handshake | [oandrew/ipod](https://github.com/oandrew/ipod) | MIT |
| picotool (release packages only) | [raspberrypi/picotool](https://github.com/raspberrypi/picotool), binaries from [pico-sdk-tools](https://github.com/raspberrypi/pico-sdk-tools) | BSD-3-Clause |
| PicoPod Tool packaging | [PyInstaller](https://pyinstaller.org) | GPL-2.0 with bootloader exception (packaged programs are not affected) |

Rockbox `apps/iap` (GPL) was read as documentation of iPod behaviour; no code was taken from it.
