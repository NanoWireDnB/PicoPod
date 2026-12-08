# iAP over USB and the PA68L0 head unit – findings

Measured with a Panasonic PA68L0 (Suzuki Swift 2011) and on a Windows PC. Sources: [G] oandrew/ipod-gadget,
[O] oandrew/ipod, [R] Rockbox `apps/iap` (read only).

## USB

- Device: VID 0x05AC, product string "iPod", 40-character serial, full speed only.
- iPod configuration (149 bytes, same as a real device dump [G]): interface 0 UAC1 audio control, interface 1 audio
  streaming (alt 1: PCM 16 bit stereo, 8–48 kHz, ISO IN 192 bytes), interface 2 HID (interrupt IN 64 bytes;
  head unit → iPod only via `SET_REPORT`).
- Profile `gadget` (default): configuration #1 mass storage without medium, #2 iPod. The PA68L0 reads all
  configurations and selects the iPod one itself; the order does not matter. Windows always selects #1, so PC tests
  use profile `pctest` (iPod configuration only, PID 0x1261).
- The Apple HID report descriptor does not work with the PA68L0 (it floods `SET_REPORT` with length 0); the
  full-speed descriptor from [G] works.
- Sample rate is set with UAC1 `SET_CUR`; the PA68L0 always uses 44.1 kHz.

## Transport and packets [O]

- HID report = `[report id][link control][payload, zero padded]`; link control 0x00 complete, 0x02 first,
  0x03 continuation, 0x01 last. The smallest report that fits is used.
- Packet = `0x55, length (1 byte, or 0x00 + 2 bytes), payload, checksum`. Payload = `lingo, command (lingo 4:
  2 bytes), [transaction id], data`. Transaction ids only after `StartIDPS` (the PA68L0 never sends it).

## Start sequence of the PA68L0

```
~0.1 s  IdentifyDeviceLingoes (General, Display Remote, Extended Interface, Digital Audio)
        iPod: ACK, GetDevAuthenticationInfo
        Radio: RetDevAuthenticationInfo (certificate, 2 sections)
        iPod: AckDevAuthenticationInfo, GetAccSampleRateCaps, GetDevAuthenticationSignature
~2 s    EnterRemoteUIMode, audio interface alt 1
~3.6 s  GetPlayStatus, GetNumPlayingTracks, SetPlayStatusChangeNotification(0x01), RequestiPodName, SetRepeat(2)
~4.4 s  PlayControl 0x07, 0x01 (toggle -> play)
~4.6 s  GetIndexedPlayingTrackArtistName / AlbumName / Title of the current index
then    GetCurrentPlayingTrackIndex every 1.2 s, GetPlayStatus polling
~57 s   RetDevAuthenticationSignature (the iPod accepts without checking)
```

- No IDPS, no lingo 2/3 traffic, no iPod authentication (`GetiPodAuthenticationInfo`): no Apple keys needed.
- Playback and metadata work before the authentication finishes.

## Track index (important for emulators)

- The head unit **re-reads the track info only when the index changes**, and only if the new index is **below the
  track count** it read at start (`GetNumPlayingTracks`). The count is read again only at start and after its own
  restart sequence.
- PicoPod therefore reports a constant count (100) and a virtual index that steps on every new track, including
  the placeholder ("PicoPod / No Device") before the phone is connected.
- Next: `SetCurrentPlayingTrack(n+1)` (the head unit computes the index, with wrap-around), then `PlayControl 0x07`.
- Previous, shortly after track start: `SetCurrentPlayingTrack(n-1)`. Previous during a track: `PlayControl 0x01`
  (pause), `0x04`, `SetCurrentPlayingTrack(n)`, `0x07`, `0x01` (play) = restart the track.

## Buttons

| Action (radio and steering wheel identical) | Commands |
|---|---|
| Play/Pause | `PlayControl 0x07`, `0x01` (toggle) |
| Hold Next / Previous (~3 s, beep) | `PlayControl 0x05` / `0x06`, release: `0x07` |
| Source FM / radio off | `0x07`, `0x01` (pause) |
| Back to USB / power on | `0x07`, `0x01` (play) |

PicoPod maps these to AVRCP: toggle → PLAY/PAUSE by state, next/previous → FORWARD/BACKWARD, 0x05/0x06 →
FAST_FORWARD/REWIND held, 0x07 → release.

## USB audio

- Missed ISO packets are not visible in a PC recording (Windows WASAPI exclusive delivers the nominal rate); count
  them on the device instead (log record `USB_ISO`). The first value after `SET_INTERFACE` includes the start gap.
- Flash writes must not stall the core that serves USB: the firmware runs from RAM (`copy_to_ram`), only core 0
  writes flash, core 1 (USB, iAP) is blocked from flash access by the MPU. Result in the car: 0 missed frames.
- TinyUSB 0.18 (rp2040 port) does not close ISO endpoints on an alt setting change; a pending packet caused
  `panic("ep was already available")` on the next stream start (handled in `usb_dev.c`).

## Bluetooth

- A2DP sink, SBC 44.1 kHz. Phone and USB clocks drift; the PCM ring fill level controls a resampler
  (factor 1.00000 / 1.00049 observed, 0 underruns/overruns while playing).
- Android does not open AVRCP by itself and does not reconnect A2DP after the Pico restarts; PicoPod connects
  both. iOS opens AVRCP itself when it connects.
- An outgoing connection attempt holds an AVDTP connection for the page timeout (~15 s). With one AVDTP
  connection, another phone got only AVRCP (iOS does not retry A2DP): `MAX_NR_AVDTP_CONNECTIONS` 2.
- The head unit sends Play ~2 s before the phone is connected; PicoPod keeps this wish and sends PLAY once AVRCP
  is up, repeated every 2 s for up to 30 s while the phone does not play.
- Never report "stopped" (status 0, notification 0x00) to the PA68L0 when the phone stops: the radio then stays silent
  and reads no new tracks, even when the phone plays again, until a key is pressed. Reported as paused instead.
- No sniff mode: the phone then answers AVRCP requests later than BTstack's response timeout (250 ms) and the answer
  is lost.
- Spotify on iOS sends two track infos per change ~0.5 s apart (new length with old title first): only one index
  step without a new next/previous within 1.5 s.
- Android without an active media app reports the title "Not Provided" and status stopped. PLAY may still wake the
  last app: Spotify started on the 2nd PLAY (Android 17, background usage "Unrestricted").
- Disconnect reasons: phone "disconnect" 0x13, Android Bluetooth off 0x15, iPhone Bluetooth off 0x13.
- Seeking via AVRCP FAST_FORWARD/REWIND works in VLC and Audible (Android) and in Apple Music and Spotify (iOS);
  Spotify on Android ignores it (app limitation). AVRCP has no "set position" command.
