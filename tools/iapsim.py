"""Head unit simulator: talks iAP to the Pico over the real USB HID interface (Windows hidapi).

This is an iAP protocol level simulation through the device's real USB stack. It is not a
full USB host emulation: Windows performs enumeration, always selects configuration #1 and
sends output reports via SET_REPORT itself (requires preset "pctest" or "single" with a PID
not claimed by other drivers).

Usage:
  iapsim.py test [scenario ...]     run scenarios (default: all) and check responses
  iapsim.py phone                   picopod with a phone: read metadata, play/pause, next/prev and
                                    seek like the PA68L0 and print the results (phone must play a playlist)
  iapsim.py replay log.json [--session N]
                                    replay accessory->iPod packets exported by plog.py --replay
                                    and compare the responses with the recorded ones
"""
import argparse
import json
import struct
import sys
import time

import iaplib

APPLE_VID = 0x05AC


class Radio:
    def __init__(self, in_reports=iaplib.FULLSPEED_IN, out_reports=iaplib.FULLSPEED_OUT):
        import hid
        devs = [d for d in hid.enumerate(APPLE_VID, 0) if d["usage_page"] == 0xFF00]
        if not devs:
            raise SystemExit("no iAP HID interface found (preset 'pctest' active?)")
        self.h = hid.device()
        self.h.open_path(devs[0]["path"])
        self.h.set_nonblocking(False)
        self.out_reports = out_reports
        self.asm = iaplib.ReportAssembler(in_reports)
        self.max_in = max(l for _, l in in_reports) + 1
        self.trx = False
        self.next_trx = 0
        self.pending = []

    def close(self):
        self.h.close()

    def send_raw(self, payload: bytes):
        for rep in iaplib.split_reports(iaplib.build_packet(payload), self.out_reports):
            self.h.write(rep)

    def send(self, lingo, cmd, data=b""):
        trx = None
        if self.trx:
            self.next_trx += 1
            trx = self.next_trx
        self.send_raw(iaplib.make_command(lingo, cmd, data, trx))
        return trx

    def _read_packets(self, timeout):
        rep = self.h.read(self.max_in, int(timeout * 1000))
        if not rep:
            return []
        frame = self.asm.feed(bytes(rep))
        if frame is None:
            return []
        pkts = []
        for payload, err in iaplib.parse_frame(frame):
            if err:
                raise AssertionError(f"frame error {err}: {frame.hex(' ')}")
            pkts.append(iaplib.split_command(payload, self.trx))
        return pkts

    def expect(self, lingo, cmd, timeout=1.5):
        """Waits for a packet with lingo/cmd; returns (trx, data). Other packets are kept."""
        for i, p in enumerate(self.pending):
            if p[0] == lingo and p[1] == cmd:
                del self.pending[i]
                return p[2], p[3]
        deadline = time.time() + timeout
        while time.time() < deadline:
            for p in self._read_packets(max(0.01, deadline - time.time())):
                if p[0] == lingo and p[1] == cmd:
                    return p[2], p[3]
                self.pending.append(p)
        got = ", ".join(iaplib.command_name(p[0], p[1]) for p in self.pending) or "nothing"
        raise AssertionError(f"expected {iaplib.command_name(lingo, cmd)}, got {got}")

    def expect_ack(self, lingo, acked_cmd, status=0x00, timeout=1.5):
        ack_cmd = {0x00: 0x02, 0x02: 0x01, 0x03: 0x00, 0x04: 0x0001, 0x0A: 0x01}[lingo]
        while True:
            _, d = self.expect(lingo, ack_cmd, timeout)
            got_cmd = struct.unpack(">H", d[1:3])[0] if lingo == 0x04 else d[1]
            if got_cmd != acked_cmd:
                continue
            if d[0] == 0x06 and status != 0x06:      # pending, wait for the final ACK
                continue
            if d[0] != status:
                raise AssertionError(f"ACK for {iaplib.command_name(lingo, acked_cmd)}: status "
                                     f"{iaplib.ACK_STATUS.get(d[0], d[0])}, expected {iaplib.ACK_STATUS.get(status)}")
            return d

    def drain(self, seconds=0.3):
        end = time.time() + seconds
        while time.time() < end:
            self.pending.extend(self._read_packets(0.05))
        got, self.pending = self.pending, []
        return got


def cstr(d: bytes) -> str:
    return d.split(b"\0")[0].decode()


# ---------------------------------------------------------------------------------------
# Scenarios (expected values: firmware/src/sim/player.c, firmware/src/iap/iap.c)

TITLES = ["Test Track 01", "Test Track 02", "Test Track 03"]
ARTISTS = ["Pico Artist A", "Pico Artist B", "Pico Artist C"]


def scenario_identify(r: Radio):
    r.trx = False
    r.send(0x00, 0x13, struct.pack(">III", 0x15, 0, 0))     # general + simple remote + extended
    r.expect_ack(0x00, 0x13)
    r.send(0x00, 0x07)
    assert cstr(r.expect(0x00, 0x08)[1]) == "PicoPod"
    r.send(0x00, 0x09)
    assert len(r.expect(0x00, 0x0A)[1]) == 3
    r.send(0x00, 0x0D)
    _, d = r.expect(0x00, 0x0E)
    assert struct.unpack(">I", d[:4])[0] == 0x00130200 and cstr(d[4:]) == "MC293"   # PID 0x1261 profile
    r.send(0x00, 0x0F, b"\x04")
    assert r.expect(0x00, 0x10)[1] == bytes([4, 1, 12])
    r.send(0x00, 0x0F, b"\x09")
    r.expect_ack(0x00, 0x0F, status=0x04)
    r.send(0x00, 0x05)
    r.expect_ack(0x00, 0x05)
    r.send(0x00, 0x03)
    assert r.expect(0x00, 0x04)[1] == b"\x01"


def scenario_metadata(r: Radio):
    r.send(0x04, 0x0035)
    assert struct.unpack(">I", r.expect(0x04, 0x0036)[1])[0] == 3
    for i in range(3):
        r.send(0x04, 0x0020, struct.pack(">I", i))
        assert cstr(r.expect(0x04, 0x0021)[1]) == TITLES[i]
        r.send(0x04, 0x0022, struct.pack(">I", i))
        assert cstr(r.expect(0x04, 0x0023)[1]) == ARTISTS[i]
        r.send(0x04, 0x0024, struct.pack(">I", i))
        assert cstr(r.expect(0x04, 0x0025)[1]) == "Debug Album"
    r.send(0x04, 0x0018, b"\x05")
    assert struct.unpack(">I", r.expect(0x04, 0x0019)[1])[0] == 3
    r.send(0x04, 0x001A, struct.pack(">BII", 0x05, 0, 3))
    names = [cstr(r.expect(0x04, 0x001B)[1][4:]) for _ in range(3)]
    assert names == TITLES, names
    r.send(0x04, 0x001A, struct.pack(">BII", 0x05, 2, 0xFFFFFFFE))   # start + count wraps (iap.c F4)
    _, d = r.expect(0x04, 0x001B)
    assert struct.unpack(">I", d[:4])[0] == 2 and cstr(d[4:]) == TITLES[2], d.hex()
    r.send(0x04, 0x0018, b"\x7F")
    r.expect_ack(0x04, 0x0018, status=0x01)
    r.send(0x04, 0x000C, struct.pack(">BIH", 0x00, 1, 0))
    _, d = r.expect(0x04, 0x000D)
    assert d[0] == 0 and struct.unpack(">I", d[5:9])[0] == 200000


def scenario_playback(r: Radio):
    r.send(0x04, 0x0026, b"\x01")
    r.expect_ack(0x04, 0x0026)
    r.send(0x04, 0x0028, struct.pack(">I", 0))
    r.expect_ack(0x04, 0x0028)
    r.send(0x04, 0x001C)
    _, d = r.expect(0x04, 0x001D)
    length, pos, state = struct.unpack(">IIB", d)
    assert state == 1 and length == 180000, (length, pos, state)
    r.send(0x04, 0x0029, b"\x03")                            # next
    r.expect_ack(0x04, 0x0029)
    _, d = r.expect(0x04, 0x0027)
    while d[:5] != bytes([0x01, 0, 0, 0, 1]):               # skip position / earlier track notifications
        _, d = r.expect(0x04, 0x0027)
    assert struct.unpack(">I", d[1:5])[0] == 1, f"notification track {d.hex()}"
    r.send(0x04, 0x001E)
    idx = struct.unpack(">I", r.expect(0x04, 0x001F)[1])[0]
    assert idx == 1, f"index after next: {idx}"
    r.send(0x04, 0x0028, struct.pack(">I", 0xFFFFFFFF))      # play current selection: keeps the track (iap.c F3)
    r.expect_ack(0x04, 0x0028)
    r.send(0x04, 0x001E)
    idx = struct.unpack(">I", r.expect(0x04, 0x001F)[1])[0]
    assert idx == 1, f"index after PlayCurrentSelection(-1): {idx}"
    r.send(0x04, 0x0029, b"\x04")                            # prev
    r.expect_ack(0x04, 0x0029)
    r.send(0x04, 0x001E)
    assert struct.unpack(">I", r.expect(0x04, 0x001F)[1])[0] == 0
    r.send(0x04, 0x0029, b"\x01")                            # toggle -> paused
    r.expect_ack(0x04, 0x0029)
    r.send(0x04, 0x001C)
    d = r.expect(0x04, 0x001D)[1]
    assert d[8] == 2, f"state after toggle: {d.hex()}"
    r.send(0x04, 0x0026, b"\x00")
    r.expect_ack(0x04, 0x0026)
    r.drain()


def play_position(r: Radio) -> int:
    r.send(0x04, 0x001C)
    return struct.unpack(">IIB", r.expect(0x04, 0x001D)[1])[1]


def expect_play_notification(r: Radio, code: int):
    """Waits for PlayStatusChangeNotification <code> without value, skipping position updates."""
    for _ in range(30):                                      # position updates arrive every 500 ms
        _, d = r.expect(0x04, 0x0027)
        if d == bytes([code]):
            return
    raise AssertionError(f"no PlayStatusChangeNotification 0x{code:02X}")


def scenario_seek(r: Radio):
    # Simulated FF/REW speed 8x (player.c SEEK_SPEED), car sequence 0x05/0x06 ... 0x07 (docs/protocol.md).
    r.send(0x04, 0x0028, struct.pack(">I", 0))               # play track 0
    r.expect_ack(0x04, 0x0028)
    r.send(0x04, 0x0026, b"\x01")                            # notifications incl. bit 0 (seek stop)
    r.expect_ack(0x04, 0x0026)
    p0 = play_position(r)
    r.send(0x04, 0x0029, b"\x05")                            # start fast forward
    r.expect_ack(0x04, 0x0029)
    time.sleep(1.0)
    p1 = play_position(r)
    assert p1 - p0 >= 6000, f"forward seek moved {p1 - p0} ms in 1 s"
    r.send(0x04, 0x0029, b"\x07")                            # end
    r.expect_ack(0x04, 0x0029)
    expect_play_notification(r, 0x02)
    p2 = play_position(r)
    time.sleep(1.0)
    p3 = play_position(r)
    assert 500 <= p3 - p2 <= 1500, f"normal playback after seek moved {p3 - p2} ms in 1 s"
    r.send(0x04, 0x0029, b"\x06")                            # start rewind
    r.expect_ack(0x04, 0x0029)
    time.sleep(0.5)
    p4 = play_position(r)
    assert p4 <= p3 - 2000, f"rewind: {p3} -> {p4} ms"
    r.send(0x04, 0x0029, b"\x07")
    r.expect_ack(0x04, 0x0029)
    expect_play_notification(r, 0x03)
    r.send(0x04, 0x0029, b"\x0B")                            # pause
    r.expect_ack(0x04, 0x0029)
    r.send(0x04, 0x0029, b"\x05")                            # seek while paused is rejected [R]
    r.expect_ack(0x04, 0x0029, status=0x02)
    r.send(0x04, 0x0026, b"\x00")
    r.expect_ack(0x04, 0x0026)
    r.drain()


def scenario_buttons(r: Radio):
    r.send(0x04, 0x001E)
    start = struct.unpack(">I", r.expect(0x04, 0x001F)[1])[0]
    r.send(0x02, 0x00, b"\x08")                              # next track pressed
    r.send(0x02, 0x00, b"\x00")                              # released
    time.sleep(0.1)
    r.send(0x04, 0x001E)
    assert struct.unpack(">I", r.expect(0x04, 0x001F)[1])[0] == (start + 1) % 3
    r.send(0x03, 0x0F)                                       # display remote GetPlayStatus
    _, d = r.expect(0x03, 0x10)
    assert len(d) == 13


def scenario_auth(r: Radio):
    r.trx = False
    r.send(0x00, 0x13, struct.pack(">III", (1 << 0) | (1 << 4) | (1 << 10), 0x02, 0x00000200))
    r.expect_ack(0x00, 0x13)
    r.expect(0x00, 0x14)                                     # GetDevAuthenticationInfo
    cert = bytes(range(256)) * 2                             # synthetic test data, not a certificate
    r.send(0x00, 0x15, bytes([2, 0, 0, 1]) + cert[:400])
    r.expect_ack(0x00, 0x15)
    r.send(0x00, 0x15, bytes([2, 0, 1, 1]) + cert[400:])
    assert r.expect(0x00, 0x16)[1] == b"\x00"
    r.expect(0x0A, 0x02)                                     # GetAccSampleRateCaps
    _, ch = r.expect(0x00, 0x17)
    assert len(ch) == 21 and ch[-1] == 1
    r.send(0x0A, 0x03, struct.pack(">III", 32000, 44100, 48000))
    assert struct.unpack(">I", r.expect(0x0A, 0x04)[1][:4])[0] == 44100
    r.send(0x00, 0x18, bytes(128))
    assert r.expect(0x00, 0x19)[1] == b"\x00"


def scenario_unknown(r: Radio):
    r.send(0x04, 0x00F0)
    r.expect_ack(0x04, 0x00F0, status=0x04)
    r.send(0x00, 0x7F)
    r.expect_ack(0x00, 0x7F, status=0x05)


def scenario_idps(r: Radio):
    r.trx = True
    r.next_trx = 0
    t = r.send(0x00, 0x38)
    rt, _ = r.expect(0x00, 0x02)
    assert rt == t, (rt, t)
    ident = bytes([0x00, 0x00, 3, 0x00, 0x04, 0x0A]) + struct.pack(">II", 0x02, 0x200)
    caps = bytes([0x00, 0x01]) + struct.pack(">Q", 0x11)
    t = r.send(0x00, 0x39, bytes([2, len(ident)]) + ident + bytes([len(caps)]) + caps)
    rt, d = r.expect(0x00, 0x3A)
    assert rt == t and d[0] == 2, (rt, t, d.hex())
    t = r.send(0x00, 0x3B, b"\x00")
    rt, d = r.expect(0x00, 0x3C)
    assert rt == t and d == b"\x00"
    r.expect(0x00, 0x14)
    r.trx = False
    r.send(0x00, 0x13, struct.pack(">III", 0x15, 0, 0))      # back to non-IDPS mode for later tests
    r.expect_ack(0x00, 0x13)


SCENARIOS = {
    "identify": scenario_identify,
    "metadata": scenario_metadata,
    "playback": scenario_playback,
    "seek": scenario_seek,
    "buttons": scenario_buttons,
    "auth": scenario_auth,
    "unknown": scenario_unknown,
    "idps": scenario_idps,
}


def phone_info(r: Radio) -> dict:
    r.send(0x04, 0x001C)
    length, pos, state = struct.unpack(">IIB", r.expect(0x04, 0x001D)[1])
    r.send(0x04, 0x001E)
    idx = struct.unpack(">I", r.expect(0x04, 0x001F)[1])[0]
    r.send(0x04, 0x0035)
    count = struct.unpack(">I", r.expect(0x04, 0x0036)[1])[0]
    text = {}
    for name, get, ret in (("title", 0x0020, 0x0021), ("artist", 0x0022, 0x0023), ("album", 0x0024, 0x0025)):
        r.send(0x04, get, struct.pack(">I", idx))
        text[name] = r.expect(0x04, ret)[1].split(b"\x00")[0].decode(errors="replace")
    return {"index": idx, "count": count, "state": {0: "stopped", 1: "playing", 2: "paused"}.get(state, state),
            "pos_s": round(pos / 1000, 1), "length_s": round(length / 1000, 1), **text}


def wait_track_change(r: Radio, timeout=6.0) -> bool:
    end = time.time() + timeout
    while time.time() < end:
        try:
            _, d = r.expect(0x04, 0x0027, timeout=max(0.1, end - time.time()))
        except AssertionError:
            return False
        if d[:1] == b"\x01":
            return True
    return False


def cmd_phone(args):
    """Head unit sequence against the phone (via picopod). Prints what happened; the phone display
    is the reference. Waits are generous because AVRCP and the phone react within ~1 s."""
    r = Radio()
    try:
        r.trx = False
        r.send(0x00, 0x13, struct.pack(">III", 0x15, 0, 0))
        r.expect_ack(0x00, 0x13)
        r.send(0x04, 0x0026, b"\x01")
        r.expect_ack(0x04, 0x0026)
        print("start      ", phone_info(r))
        r.send(0x04, 0x0029, b"\x01")                    # toggle
        r.expect_ack(0x04, 0x0029)
        time.sleep(3)
        print("toggle     ", phone_info(r))
        r.send(0x04, 0x0029, b"\x01")
        r.expect_ack(0x04, 0x0029)
        time.sleep(3)
        info = phone_info(r)
        print("toggle     ", info)
        r.drain(0.2)
        r.send(0x04, 0x0037, struct.pack(">I", (info["index"] + 1) % info["count"]))   # radio "next"
        r.expect_ack(0x04, 0x0037)
        changed = wait_track_change(r)
        time.sleep(1)
        print("next       ", "notified" if changed else "NO notification", phone_info(r))
        info = phone_info(r)
        r.drain(0.2)
        r.send(0x04, 0x0037, struct.pack(">I", (info["index"] + info["count"] - 1) % info["count"]))   # "prev"
        r.expect_ack(0x04, 0x0037)
        changed = wait_track_change(r)
        time.sleep(1)
        print("prev       ", "notified" if changed else "NO notification", phone_info(r))
        p0 = phone_info(r)["pos_s"]
        r.send(0x04, 0x0029, b"\x05")                    # start fast forward
        r.expect_ack(0x04, 0x0029)
        time.sleep(3)
        r.send(0x04, 0x0029, b"\x07")                    # end
        r.expect_ack(0x04, 0x0029)
        time.sleep(2.5)
        info = phone_info(r)
        print(f"ff 3 s     position {p0} -> {info['pos_s']} s (normal playback would add ~5.5 s)", info)
        p0 = info["pos_s"]
        r.send(0x04, 0x0029, b"\x06")                    # start rewind
        r.expect_ack(0x04, 0x0029)
        time.sleep(3)
        r.send(0x04, 0x0029, b"\x07")                    # end
        r.expect_ack(0x04, 0x0029)
        time.sleep(2.5)
        info = phone_info(r)
        print(f"rew 3 s    position {p0} -> {info['pos_s']} s (normal playback would add ~5.5 s)", info)
        r.send(0x04, 0x0026, b"\x00")
        r.expect_ack(0x04, 0x0026)
    finally:
        r.close()
    return 0


def cmd_test(args):
    names = args.scenarios or list(SCENARIOS)
    r = Radio(iaplib.APPLE_IN, iaplib.APPLE_OUT) if args.apple_hid else Radio()
    failed = 0
    try:
        for n in names:
            t0 = time.time()
            try:
                SCENARIOS[n](r)
                print(f"PASS {n} ({time.time() - t0:.2f}s)")
            except AssertionError as e:
                failed += 1
                print(f"FAIL {n}: {e!r}")
            r.drain(0.2)
    finally:
        r.close()
    print(f"{len(names) - failed}/{len(names)} scenarios passed")
    return 1 if failed else 0


def cmd_replay(args):
    with open(args.file) as f:
        sessions = json.load(f)
    if args.session is not None:
        sessions = [s for s in sessions if s["session"] == args.session]
    r = Radio()
    mismatches = 0
    try:
        for s in sessions:
            print(f"session {s['session']} ({s['config']})")
            pkts = s["packets"]
            recorded = [p for p in pkts if p["dir"] == "tx"]
            got = []
            last_t = None
            for p in pkts:
                if p["dir"] != "rx":
                    continue
                if last_t is not None:
                    time.sleep(min(max(p["t"] - last_t, 0), args.max_gap))
                last_t = p["t"]
                r.trx = bool(p["flags"] & 1)
                r.send_raw(bytes.fromhex(p["payload"]))
                got.extend(r.drain(0.05))
            got.extend(r.drain(0.5))
            rec_ids = [(iaplib.split_command(bytes.fromhex(p["payload"]), bool(p["flags"] & 1))[:2]) for p in recorded]
            got_ids = [g[:2] for g in got]
            # Position notifications depend on timing; compare without them.
            def strip(ids):
                return [i for i in ids if not (i[0] == 0x04 and i[1] == 0x27) and not (i[0] == 0x03 and i[1] == 0x09)]
            a, b = strip(rec_ids), strip(got_ids)
            if a == b:
                print(f"  OK: {len(b)} responses match the recording")
            else:
                mismatches += 1
                print(f"  MISMATCH: recorded {len(a)} vs replayed {len(b)} responses")
                for i in range(max(len(a), len(b))):
                    x = iaplib.command_name(*a[i]) if i < len(a) else "-"
                    y = iaplib.command_name(*b[i]) if i < len(b) else "-"
                    if x != y:
                        print(f"   #{i}: recorded {x:40} replayed {y}")
    finally:
        r.close()
    return 1 if mismatches else 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    t = sub.add_parser("test")
    t.add_argument("scenarios", nargs="*", choices=list(SCENARIOS) + [[]])
    t.add_argument("--apple-hid", action="store_true", help="device uses the Apple report descriptor")
    t.set_defaults(func=cmd_test)
    sub.add_parser("phone").set_defaults(func=cmd_phone)
    rp = sub.add_parser("replay")
    rp.add_argument("file")
    rp.add_argument("--session", type=int)
    rp.add_argument("--max-gap", type=float, default=0.2, help="cap pauses between packets (s)")
    rp.set_defaults(func=cmd_replay)
    args = ap.parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
