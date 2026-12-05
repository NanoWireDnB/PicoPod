"""Digital audio checks of the iPod emulation from the Windows PC (USB Audio Class 1 capture).

Windows binds its inbox USB audio driver to the iPod audio interface ("Mikrofon (iPod)").
WASAPI exclusive mode makes Windows set the sampling rate on the device (UAC1 SET_CUR), so
the captured samples are the device's PCM without resampling.

Usage:
  audiotest.py tone [--seconds 3] [--rate 44100]   start playback via iAP, record, analyse test tone
  audiotest.py load [--seconds 60]                 test tone while polling like the PA68L0 (flash log load);
                                                   missed ISO frames are checked afterwards: plog.py --iso-check
  audiotest.py bootsel                             request BOOTSEL via the rate sequence 8000/11025/8000
  audiotest.py gentone out.wav [--hz 440 --minutes 5]
                                                   sine test file for the phone (picopod Bluetooth test)
  audiotest.py bt [--seconds 180] [--hz 440]       record while the phone plays the test file via Bluetooth;
                                                   checks frequency, dropouts and discontinuities
"""
import argparse
import math
import struct
import sys
import time
import wave

import numpy as np
import sounddevice as sd

EXPECTED_HZ = [440, 554, 659]          # firmware/src/sim/player.c
EXPECTED_AMPLITUDE = 1000


def find_device():
    apis = {i: a["name"] for i, a in enumerate(sd.query_hostapis())}
    for i, d in enumerate(sd.query_devices()):
        if "iPod" in d["name"] and d["max_input_channels"] >= 2 and "WASAPI" in apis[d["hostapi"]]:
            return i
    raise SystemExit("WASAPI capture device 'Mikrofon (iPod)' not found")


def record(dev, rate, seconds):
    ws = sd.WasapiSettings(exclusive=True)
    data = sd.rec(int(rate * seconds), samplerate=rate, channels=2, dtype="int16", device=dev,
                  extra_settings=ws, blocking=True)
    return data


def start_playback(track=0):
    from iapsim import Radio
    r = Radio()
    try:
        r.send(0x04, 0x0028, struct.pack(">I", track))      # PlayCurrentSelection
        r.expect_ack(0x04, 0x0028)
    finally:
        r.close()


def analyse(data, rate, expected_hz):
    left = data[:, 0].astype(np.float64)
    right = data[:, 1].astype(np.float64)
    # Skip the start: the device begins streaming when the interface is activated.
    skip = int(rate * 0.3)
    x = left[skip:]
    spec = np.abs(np.fft.rfft(x * np.hanning(len(x))))
    freqs = np.fft.rfftfreq(len(x), 1 / rate)
    peak = freqs[np.argmax(spec)]
    amp = np.max(np.abs(x))
    # Dropouts: runs of >= 2 ms of near-zero samples inside the signal.
    quiet = np.abs(x) < 50
    runs, cur = [], 0
    for q in quiet:
        cur = cur + 1 if q else 0
        if cur == int(rate * 0.002):
            runs.append(1)
    # Discontinuities (lost/duplicated packets, phase jumps): the 256-point table sine of the
    # firmware has a second difference of at most ~45 LSB at amplitude 1000; a glitch is far larger.
    d2 = np.abs(np.diff(x, 2))
    glitches = int(np.count_nonzero(d2 > 150))
    result = {
        "peak_hz": round(float(peak), 1), "amplitude": int(amp), "lr_identical": bool(np.array_equal(left, right)),
        "dropouts_2ms": len(runs), "glitches": glitches, "max_d2": int(d2.max()) if len(d2) else 0,
    }
    ok = (abs(peak - expected_hz) < 3 and abs(amp - EXPECTED_AMPLITUDE) < 60 and not runs and glitches == 0
          and result["lr_identical"])
    return ok, result


def cmd_tone(args):
    dev = find_device()
    start_playback(args.track)
    time.sleep(0.2)
    data = record(dev, args.rate, args.seconds)
    ok, res = analyse(data, args.rate, EXPECTED_HZ[args.track])
    print(("PASS" if ok else "FAIL"), f"rate={args.rate}", res)
    return 0 if ok else 1


def poll_like_head_unit(r, seconds):
    """Lingo 4 polling pattern of the PA68L0 (docs/protocol.md): status ~3/s, metadata every ~3 s.
    Each packet produces several log records, i.e. continuous flash writes. Returns the poll count."""
    end, n = time.monotonic() + seconds, 0
    while time.monotonic() < end:
        r.send(0x04, 0x001C)                                 # GetPlayStatus
        r.expect(0x04, 0x001D)
        r.send(0x04, 0x001E)                                 # GetCurrentPlayingTrackIndex
        r.expect(0x04, 0x001F)
        if n % 10 == 0:
            for get, ret in ((0x0020, 0x0021), (0x0022, 0x0023), (0x0024, 0x0025)):   # title, artist, album
                r.send(0x04, get, struct.pack(">I", 0))
                r.expect(0x04, ret)
        r.pending.clear()                                    # notifications are not evaluated here
        n += 1
        time.sleep(0.3)
    return n


def cmd_load(args):
    from iapsim import Radio
    dev = find_device()
    r = Radio()
    chunks = []
    try:
        r.send(0x04, 0x0028, struct.pack(">I", 0))          # PlayCurrentSelection track 0
        r.expect_ack(0x04, 0x0028)
        ws = sd.WasapiSettings(exclusive=True)
        with sd.InputStream(samplerate=args.rate, channels=2, dtype="int16", device=dev, extra_settings=ws,
                            callback=lambda indata, frames, t, status: chunks.append(indata.copy())):
            polls = poll_like_head_unit(r, args.seconds)
    finally:
        r.close()
    ok, res = analyse(np.concatenate(chunks), args.rate, EXPECTED_HZ[0])
    print(("PASS" if ok else "FAIL"), f"rate={args.rate} polls={polls}", res)
    return 0 if ok else 1


def cmd_gentone(args):
    rate, amp = 44100, 16384                                 # -6 dBFS, mono
    n = int(rate * 60 * args.minutes)
    t = np.arange(n)
    pcm = (amp * np.sin(2 * math.pi * args.hz * t / rate)).astype("<i2")
    with wave.open(args.out, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(pcm.tobytes())
    print(f"wrote {args.out}: {args.hz} Hz, {args.minutes} min, {rate} Hz mono")
    return 0


def analyse_bt(data, rate, hz):
    """Sine of unknown amplitude after SBC + resampling. A discontinuity shows as a second difference
    far above the sine's own maximum A*(2*pi*f/fs)^2 (SBC/resampling noise is a few LSB).
    The check starts 100 ms after the tone first appears (before: silence until the phone streams)."""
    full = data[:, 0].astype(np.float64)
    loud = np.flatnonzero(np.abs(full) > 0.5 * np.percentile(np.abs(full), 99.9))
    if len(loud) == 0:
        return False, {"seconds": round(len(full) / rate, 1), "error": "no signal"}
    start = int(loud[0]) + int(rate * 0.1)
    x = full[start:]
    t0 = start / rate
    spec = np.abs(np.fft.rfft(x * np.hanning(len(x))))
    peak = float(np.fft.rfftfreq(len(x), 1 / rate)[np.argmax(spec)])
    amp = float(np.percentile(np.abs(x), 99.9))
    quiet = np.abs(x) < max(50.0, amp * 0.02)
    runs, cur = [], 0
    for i, q in enumerate(quiet):
        cur = cur + 1 if q else 0
        if cur == int(rate * 0.002):
            runs.append(round(i / rate + t0, 3))
    d2 = np.abs(np.diff(x, 2))
    limit = 3 * amp * (2 * math.pi * hz / rate) ** 2 + 100
    idx = np.flatnonzero(d2 > limit)
    # one discontinuity usually exceeds the limit on 2-3 neighbouring samples
    events = [int(i) for k, i in enumerate(idx) if k == 0 or i - idx[k - 1] > 10]
    result = {
        "signal_from_s": round(t0, 2), "seconds": round(len(x) / rate, 1), "peak_hz": round(peak, 1), "amplitude": int(amp),
        "dropouts_2ms": len(runs), "dropout_t": runs[:10], "glitches": len(events),
        "glitch_t": [round(i / rate + t0, 3) for i in events[:10]], "limit_d2": int(limit),
    }
    ok = abs(peak - hz) < 3 and amp > 1000 and not runs and not events
    return ok, result


def cmd_bt(args):
    dev = find_device()
    chunks = []
    ws = sd.WasapiSettings(exclusive=True)
    print(f"recording {args.seconds:.0f} s - phone must play the {args.hz} Hz test file")
    with sd.InputStream(samplerate=args.rate, channels=2, dtype="int16", device=dev, extra_settings=ws,
                        callback=lambda indata, frames, t, status: chunks.append(indata.copy())):
        time.sleep(args.seconds)
    ok, res = analyse_bt(np.concatenate(chunks), args.rate, args.hz)
    print(("PASS" if ok else "FAIL"), f"rate={args.rate}", res)
    return 0 if ok else 1


def cmd_bootsel(_args):
    dev = find_device()
    for rate in (8000, 11025, 8000):
        record(dev, rate, 0.3)
    print("rate sequence sent")


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    t = sub.add_parser("tone")
    t.add_argument("--seconds", type=float, default=3.0)
    t.add_argument("--rate", type=int, default=44100)
    t.add_argument("--track", type=int, default=0, choices=[0, 1, 2])
    t.set_defaults(func=cmd_tone)
    ld = sub.add_parser("load")
    ld.add_argument("--seconds", type=float, default=60.0)
    ld.add_argument("--rate", type=int, default=44100)
    ld.set_defaults(func=cmd_load)
    sub.add_parser("bootsel").set_defaults(func=cmd_bootsel)
    g = sub.add_parser("gentone")
    g.add_argument("out")
    g.add_argument("--hz", type=float, default=440.0)
    g.add_argument("--minutes", type=float, default=5.0)
    g.set_defaults(func=cmd_gentone)
    b = sub.add_parser("bt")
    b.add_argument("--seconds", type=float, default=180.0)
    b.add_argument("--hz", type=float, default=440.0)
    b.add_argument("--rate", type=int, default=44100)
    b.set_defaults(func=cmd_bt)
    args = ap.parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
