# PicoPod

Bluetooth audio for car radios that only support an iPod over USB. A Raspberry Pi Pico 2 W plugged into the
radio's USB port pretends to be an iPod and plays what the phone sends via Bluetooth. The radio shows title and
artist, and its buttons and steering wheel controls work as with an iPod.

Why: many cars from around 2008–2014 have a USB port with iPod support but no Bluetooth audio, or only for calls.
- Android phones were supported only as USB storage (music files on the phone). Android replaced USB mass storage
  with MTP in version 4, which these radios do not support. Streaming with track info never worked.
- iPhones still connect, but with newer iOS versions the radio shows no track info. Observed on the PA68L0:
  iOS 12.5.8 (iPhone 5s) shows titles, iOS 17/18 (iPhone SE 2nd gen) and iOS 27.2.1 do not.
- FM transmitters and AUX adapters lose the radio integration (display, buttons).

## What works

Tested with a Panasonic PA68L0 (Suzuki Swift 2011), Android 17 and iOS 27.2.1.

| Function | Spotify (Android) | VLC (Android) | Audible (Android) | Spotify (iOS) | Apple Music (iOS) |
|---|---|---|---|---|---|
| Audio | ✓ | ✓ | ✓ | ✓ | ✓ |
| Title / artist / album on the radio | ✓ | ✓ | ✓ ¹ | ✓ | ✓ |
| Play / pause | ✓ | ✓ | ✓ | ✓ | ✓ |
| Next / previous | ✓ | ✓ | ✓ ² | ✓ | ✓ |
| Seek (hold next / previous) | – ³ | ✓ | ✓ | ✓ | ✓ |

¹ Chapter as title, book as album. ² Audible skips 30 s. ³ Spotify on Android ignores Bluetooth seek commands.

| Phone level | Android | iOS |
|---|---|---|
| Reconnect after ignition on, playback starts by itself | ✓ | ✓ |
| Pairing a new phone only with the Pico's BOOTSEL button | ✓ | ✓ |

How: the Pico receives audio via Bluetooth A2DP and sends it to the radio as USB audio (UAC1). Metadata and
control use AVRCP towards the phone and iAP (the iPod accessory protocol) towards the radio.

Limitations:
- Browsing the phone's library from the radio is not supported; the radio sees a virtual playlist of 100 tracks
  and steps through it with next/previous. Track numbers on the radio do not match the phone's playlist.
- The Pico reconnects only to the last connected phone. Other paired phones connect from the phone.
- One phone at a time: while a phone is connected, other phones are rejected. To pair or use another phone,
  disconnect the first one.
- The phone decides whether Play wakes a closed media app. A force-stopped app on Android cannot be started from the
  radio ("No Title").
- Android: if Spotify does not start by itself after a longer break, allow background usage **Unrestricted** for
  Spotify (Settings > Apps > Spotify > Battery).
- Only tested with one radio. Others may behave differently; see [Troubleshooting](#log-for-bug-reports).

## How it works

```mermaid
flowchart LR
    Phone["Phone<br/>Android / iOS"] -- "Bluetooth<br/>A2DP audio (SBC)<br/>AVRCP metadata, control" --> BT
    subgraph Pico["Raspberry Pi Pico 2 W"]
        subgraph C0["Core 0"]
            BT["CYW43 + BTstack<br/>A2DP sink, AVRCP controller"]
            DEC["SBC decoder<br/>+ resampler"]
            PL["Player state<br/>(virtual playlist)"]
            LOG["Flash log<br/>(optional)"]
            BT --> DEC
            BT <--> PL
        end
        subgraph C1["Core 1"]
            USB["TinyUSB device<br/>UAC1 audio + HID"]
            IAP["iAP1<br/>lingo 0 / 4 / A"]
            IAP <--> USB
        end
        DEC -- "PCM ring buffer" --> USB
        PL <-- "snapshot / commands" --> IAP
    end
    USB -- "USB: iPod emulation<br/>digital audio + iAP" --> Radio["Car radio<br/>with iPod support"]
```

| Component | Path | Purpose |
|---|---|---|
| A2DP sink | `firmware/src/bt/bt_audio.c` | SBC decoding, clock drift compensation (resampling by buffer level), pairing, reconnect |
| AVRCP player | `firmware/src/bt/bt_player.c` | Metadata, play state, commands; virtual track index for the radio |
| iAP | `firmware/src/iap/` | HID framing, lingo handlers (General, Extended Interface, Digital Audio) |
| USB | `firmware/src/usb/` | Descriptors (iPod identity), TinyUSB class driver for UAC1 audio and iAP HID |
| Log | `firmware/src/log/` | Diagnostic records in flash (off by default) |
| Config | `firmware/src/config/` | USB profile and log switch in a flash sector |

### Why there are no dropouts

The radio fetches one USB audio packet every millisecond. A single missed packet is audible as a click, so the
design keeps everything that can block away from the USB path:

1. **One core only for USB.** Core 1 runs nothing but USB and iAP (longest loop in the car: 120 µs). Bluetooth,
   SBC decoding and flash writes run on core 0 and cannot delay a USB packet.
2. **No flash stalls.** Writing flash (log, pairing keys) normally halts code that runs from flash. The firmware
   runs from RAM (`copy_to_ram`), only core 0 writes flash, and the MPU blocks any flash access from core 1.
3. **Clock drift compensation.** The phone and the radio each have their own audio clock; they differ slightly, so
   a plain buffer would run empty or overflow after a while. A ring buffer (~186 ms) sits between them; a resampler
   adjusts the rate by 0.05 % (inaudible) to keep the fill level around 70 ms.
4. **Start only when the radio listens.** Playback starts when the radio polls audio, so no extra delay builds up.

Measured in the car: 0–2 missed USB audio packets per drive during playback (60 000 packets per minute), no
buffer underruns or overruns while playing. Before point 2 was implemented, flash writes caused about 2 missed
packets per second.

Other design points:
- The radio re-reads track info only when the track index changes. Every new track gets a new index; the track
  count stays constant.
- The radio sends Play right after power on, before the phone is connected. PicoPod keeps this and starts the
  phone as soon as it is connected.

Protocol details and measurements: [docs/protocol.md](docs/protocol.md).

## Installation (end users)

You need a Raspberry Pi Pico 2 W and a USB cable for the radio's USB port. Download the package for your system
from the [releases](../../releases) (`PicoPod-windows.zip`, `-macos`, `-linux`).

1. Hold the BOOTSEL button on the Pico and plug it into the computer.
2. Start `PicoPodTool` and click **Install PicoPod**.
   Without the tool: copy `PicoPod.uf2` onto the drive `RP2350` that appeared in step 1.
3. Plug the Pico into the car's USB port and select USB/iPod as source.
4. On the phone, select **PicoPod** in the Bluetooth settings. When the Pico's LED blinks fast, press BOOTSEL
   briefly within 25 s to confirm the pairing.

LED: blinking 1×/s = waiting for the radio, on = radio connected, fast = pairing request waiting for BOOTSEL.

macOS: the tool is not signed; right-click `PicoPodTool.app` > Open. If picotool is blocked:
`xattr -dr com.apple.quarantine <folder>`.
Linux: picotool needs access to the Pico, e.g. `/etc/udev/rules.d/99-pico.rules` with
`SUBSYSTEM=="usb", ATTRS{idVendor}=="2e8a", MODE="0666"`, then replug (or run the tool with sudo).

### Log for bug reports

The firmware can record what the radio and the phone send. Off by default.

1. Install with **Install PicoPod (with log)** (or copy `PicoPod-log.uf2`). An existing log is saved to the
   `logs` folder next to the tool and the log starts empty.
2. Use it in the car until the problem occurs. Pressing BOOTSEL briefly sets a marker in the log.
3. Connect the Pico with BOOTSEL held, click **Save log...**. The `.bin` file goes into the GitHub issue;
   the `.txt` file next to it is a readable version.

**Install PicoPod** switches the log off again. The log holds about two hours of use and stops when full.

## Development

Requirements:
- Pico SDK 2.3.1 with submodules, Arm GNU Toolchain 15.2.Rel1 (`arm-none-eabi`), CMake ≥ 3.13, Ninja,
  picotool 2.3.1 and pioasm (prebuilt in [pico-sdk-tools](https://github.com/raspberrypi/pico-sdk-tools)).
- Python 3.12+ with `tools/requirements.txt` (hidapi, sounddevice, numpy) for the test tools.
- Windows: `scripts\setup.ps1` installs all of the above to `C:\pico-dev` (no system changes).

Build (any OS):
```
cmake -S firmware -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DPICO_SDK_PATH=<sdk> \
      -Dpicotool_DIR=<picotool dir> -Dpioasm_DIR=<pioasm dir>
cmake --build build --target picopod
python tools/make_release.py build/apps/picopod/picopod.uf2 dist     # PicoPod.uf2, PicoPod-log.uf2
```
`picopod_diag` (diagnostic firmware with WLAN status page and test tone) is built only with
`-DWIFI_AP_PASSWORD=<password>`.

Windows scripts (PowerShell, `powershell -ExecutionPolicy Bypass -File ...`):

| Script | Purpose |
|---|---|
| `scripts\build.ps1 [-Target picopod] [-Clean]` | Build |
| `scripts\flash.ps1 [-Target picopod] [-Preset gadget\|pctest] [-Log]` | Flash firmware and config; `-Log` saves and clears the old log |
| `scripts\get-logs.ps1` | Read and decode the log into `logs\<time>\` |
| `scripts\test.ps1` | Automated tests with `picopod_diag` on a PC |

The scripts switch the Pico into BOOTSEL by software where possible (HID debug command, eject sequence).

Test tools (`tools/`):

| Tool | Purpose |
|---|---|
| `iapsim.py` | Simulates the radio on a PC (profile `pctest`): `test` scenarios, `phone` = button sequence against a connected phone, `replay` of recorded sessions |
| `audiotest.py` | Records the USB audio on Windows: frequency, dropouts, glitches (`bt` with a 440 Hz test file on the phone) |
| `plog.py` | Decodes the flash log (`--summary`, `--iso-check`, `--replay`) |
| `picoctl.py` | Config sector images, BOOTSEL via HID |
| `picopod_tool.py` | The end-user tool (tkinter); `make_release.py` builds the release UF2 files |

Releases: pushing a tag `v*` runs `.github/workflows/release.yml` (firmware, tool for Windows/macOS/Linux,
GitHub release).

## Credits

Projects used or read during development:

- [oandrew/ipod-gadget](https://github.com/oandrew/ipod-gadget) – USB descriptors, HID reports, real device dump
- [oandrew/ipod](https://github.com/oandrew/ipod) – iAP framing, handshake, responses
- [Rockbox](https://github.com/Rockbox/rockbox) `apps/iap` – iPod-side behaviour (read only)
- [BTstack](https://github.com/bluekitchen/btstack) – A2DP sink and AVRCP examples
- [Raspberry Pi Pico SDK](https://github.com/raspberrypi/pico-sdk) and [pico-examples](https://github.com/raspberrypi/pico-examples)
- [wasdwasd0105/PicoW-usb2bt-audio](https://github.com/wasdwasd0105/PicoW-usb2bt-audio) – TinyUSB audio with BTstack on the Pico
- [mitchamador/vp-pod](https://github.com/mitchamador/vp-pod) – ESP32 iPod emulator; prev/current/next playlist concept
- [martinroger/ipodesp32](https://github.com/martinroger/ipodesp32), [chemicstry/A2DP_iPod](https://github.com/chemicstry/A2DP_iPod) – ESP32 iPod emulators
- [twinn1013/bt2iap](https://github.com/twinn1013/bt2iap) – planning notes

## License

MIT, see [LICENSE](LICENSE). Third-party parts: [THIRD_PARTY.md](THIRD_PARTY.md).
iPod is a trademark of Apple Inc. This project is not affiliated with Apple.

This project was developed with the help of Claude (Anthropic).
