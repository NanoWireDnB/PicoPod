"""Decoder for the persistent diagnostic log (flash region dump or /log.bin download).

Record format: see firmware/src/log/flashlog.h and log_types.h.

Usage:
  plog.py dump.bin                    text output of all sessions
  plog.py dump.bin --session 5        only session 5
  plog.py dump.bin --iap              only iAP / HID / marker events
  plog.py dump.bin --replay out.json  export accessory->iPod packets for tools/iapsim.py replay
  plog.py dump.bin --summary          one line per session
  plog.py dump.bin --iso-check        missed ISO frames of the last session; exit 1 if any
"""
import argparse
import json
import struct
import sys

import iaplib

PAGE = 256
MAGIC = 0xA7
HDR = struct.Struct("<BBHIHH")
SESSION = struct.Struct("<4sHHIII32s24s32s")
HEARTBEAT = struct.Struct("<QIIII")

TYPES = {
    0x01: "SESSION", 0x02: "HEARTBEAT", 0x03: "MARKER", 0x04: "TEXT", 0x05: "BUTTON", 0x06: "CONFIG",
    0x10: "USB_RESET", 0x11: "USB_SETUP", 0x12: "USB_SUSPEND", 0x13: "USB_RESUME", 0x14: "USB_UNPLUG",
    0x15: "USB_XFER", 0x16: "USB_CTRL_OUT", 0x17: "USB_STALL", 0x18: "USB_SET_CFG", 0x19: "USB_SET_ALT",
    0x1A: "USB_AUDIO_REQ", 0x1B: "USB_ISO", 0x1C: "USB_DESC", 0x1D: "USB_EP",
    0x20: "HID_OUT", 0x21: "HID_IN", 0x30: "IAP_RX", 0x31: "IAP_TX", 0x32: "IAP_ERR", 0x33: "IAP_STATE",
    0x40: "PLAYER", 0x50: "WIFI", 0x60: "BT_EVENT", 0x61: "BT_AUDIO",
}
BT_EVENT = {1: "power_on", 2: "connected", 3: "disconnected", 4: "codec_rate", 5: "stream_start",
            6: "stream_pause", 7: "stream_close", 8: "paired", 9: "playout", 10: "hci_disconnect_reason",
            11: "link_mode", 12: "avrcp", 13: "phone", 14: "play_status", 15: "avrcp_cmd", 16: "reconnect",
            17: "pair_request", 18: "pair_rejected", 19: "pair_complete", 20: "avrcp_result"}
BT_PHONE = {0: "unknown", 1: "other", 2: "apple"}
AVRCP_RESPONSE = {8: "not_implemented", 9: "accepted", 10: "rejected", 15: "interim"}
AVRCP_OPERATION = {0x44: "play", 0x46: "pause", 0x48: "rew", 0x49: "ff", 0x4B: "next", 0x4C: "prev"}
BT_CMD = {1: "play", 2: "pause", 3: "next", 4: "prev", 5: "ff", 6: "rew", 7: "seek_end"}
IAP_ERR = {1: "checksum", 2: "framing", 3: "unknown report id", 4: "tx overflow", 5: "short", 6: "unhandled"}
IAP_STATE = {1: "trx_enabled", 2: "identified(lingoes)", 3: "auth_state", 4: "ui_mode_extended",
             5: "notify_mask", 6: "sample_rate"}
STD_REQ = {0: "GET_STATUS", 1: "CLEAR_FEATURE", 3: "SET_FEATURE", 5: "SET_ADDRESS", 6: "GET_DESCRIPTOR",
           7: "SET_DESCRIPTOR", 8: "GET_CONFIGURATION", 9: "SET_CONFIGURATION", 10: "GET_INTERFACE",
           11: "SET_INTERFACE", 12: "SYNCH_FRAME"}
DESC = {1: "DEVICE", 2: "CONFIGURATION", 3: "STRING", 4: "INTERFACE", 5: "ENDPOINT", 6: "DEVICE_QUALIFIER",
        7: "OTHER_SPEED", 0x0F: "BOS", 0x21: "HID", 0x22: "HID_REPORT"}
HID_REQ = {1: "GET_REPORT", 2: "GET_IDLE", 3: "GET_PROTOCOL", 9: "SET_REPORT", 10: "SET_IDLE", 11: "SET_PROTOCOL"}
PRESETS = ["gadget", "classic", "single", "applehid", "ipodauth", "pctest"]


def crc16(data: bytes, crc: int = 0xFFFF) -> int:
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


def parse(buf: bytes):
    """Returns a list of sessions: dict(info, records, problems)."""
    sessions, cur, off = [], None, 0
    while off + HDR.size <= len(buf):
        if buf[off] == 0xFF:                       # erased: continue at next page
            off = (off // PAGE + 1) * PAGE
            continue
        magic, typ, ln, t_us, seq, crc = HDR.unpack_from(buf, off)
        end = off + HDR.size + ln
        ok = magic == MAGIC and end <= len(buf)
        if ok:
            payload = buf[off + HDR.size:end]
            ok = crc16(buf[off:off + 10] + payload) == crc
        if not ok:
            problem = f"corrupt/incomplete record at 0x{off:06X} (power loss during write?)"
            (cur["problems"] if cur else []).append(problem)
            off = (off // PAGE + 1) * PAGE
            continue
        rec = {"off": off, "type": typ, "t_us": t_us, "seq": seq, "data": payload}
        if typ == 0x01 and len(payload) >= SESSION.size:
            m, fmt, reason, sid, chip_reset, boot_us, fw, build, cfg = SESSION.unpack_from(payload)
            cur = {"id": sid, "format": fmt, "reason": reason, "chip_reset": chip_reset,
                   "fw": fw.rstrip(b"\0").decode(errors="backslashreplace"),
                   "build": build.rstrip(b"\0").decode(errors="backslashreplace"), "config": cfg,
                   "records": [], "problems": []}
            sessions.append(cur)
        if cur is None:
            off = end
            continue
        cur["records"].append(rec)
        off = end
    for s in sessions:
        resolve_time(s)
    return sessions


def resolve_time(session):
    """Extends 32-bit timestamps using wrap detection (heartbeat every 10 s guarantees order)."""
    hi, prev = 0, None
    for r in session["records"]:
        if prev is not None and r["t_us"] < prev:
            hi += 1 << 32
        prev = r["t_us"]
        r["time"] = (hi + r["t_us"]) / 1e6
    t0 = session["records"][0]["time"] if session["records"] else 0
    for r in session["records"]:
        r["rel"] = r["time"] - t0


def config_text(cfg: bytes) -> str:
    v, preset, layout, hid, pid, idps, ipod_auth, audio, wifi, reqid, log_ram = struct.unpack_from("<BBBBHBBBBBB", cfg)
    name = PRESETS[preset] if preset < len(PRESETS) else str(preset)
    return (f"preset={name} pid=0x{pid:04X} layout={'msc+ipod' if layout else 'ipod-only'} "
            f"hid={'apple' if hid else 'fullspeed'} idps={idps} ipod_auth={ipod_auth} audio={audio} wifi={wifi}"
            + (" log=ram" if log_ram else ""))


def setup_text(d: bytes) -> str:
    bm, req, val, idx, ln = struct.unpack("<BBHHH", d[:8])
    kind = (bm >> 5) & 3
    rcpt = ["dev", "itf", "ep", "other"][bm & 3]
    dirn = "IN" if bm & 0x80 else "OUT"
    if kind == 0:
        name = STD_REQ.get(req, f"STD_{req}")
        if req == 6:
            name += f" {DESC.get(val >> 8, hex(val >> 8))}[{val & 0xFF}]"
        elif req in (9, 11):
            name += f" value={val}"
    elif kind == 1:
        name = "CLASS " + (HID_REQ.get(req, f"0x{req:02X}") if rcpt == "itf" else
                           {0x01: "SET_CUR", 0x81: "GET_CUR", 0x82: "GET_MIN", 0x83: "GET_MAX", 0x84: "GET_RES"}.get(req, f"0x{req:02X}"))
    else:
        name = f"VENDOR 0x{req:02X}"
    return f"{dirn} {rcpt} {name} (bmRT=0x{bm:02X} wValue=0x{val:04X} wIndex=0x{idx:04X} wLength={ln})"


class TrxState:
    """Tracks transaction id usage like the firmware ([O] handleCmdID)."""

    def __init__(self):
        self.trx = False


def iap_text(d: bytes) -> str:
    flags, pkt = d[0], d[1:]
    if len(pkt) < 2:
        return pkt.hex(" ")
    lingo, cmd, t, data = iaplib.split_command(pkt, bool(flags & 1))
    s = f"{iaplib.command_name(lingo, cmd)} [L{lingo:02X} C{cmd:0{4 if lingo == 4 else 2}X}]"
    if t is not None:
        s += f" trx={t}"
    detail = iaplib.describe(lingo, cmd, data)
    if detail:
        s += " " + detail
    if data:
        s += " | " + data[:48].hex(" ") + (" ..." if len(data) > 48 else "")
    return s


def record_text(r) -> str:
    t, d = r["type"], r["data"]
    if t == 0x01:
        return "-"
    if t in (0x03,):
        return f"#{struct.unpack('<H', d[:2])[0]} {d[2:].decode(errors='backslashreplace')}"
    if t == 0x04:
        return d.decode(errors="backslashreplace")
    if t == 0x02 and len(d) >= HEARTBEAT.size:
        up, dropped, used, _sof, iso = HEARTBEAT.unpack_from(d)
        return f"uptime={up / 1e6:.1f}s dropped={dropped} log_used={used} iso_packets={iso}"
    if t == 0x05:
        return "short press" if d[:1] == b"\0" else "long press (next preset)"
    if t == 0x06:
        return config_text(d)
    if t == 0x10:
        return f"speed={d[0] if d else '?'}"
    if t in (0x11, 0x17) and len(d) >= 8:
        return setup_text(d)
    if t in (0x16, 0x1A) and len(d) >= 8:
        return setup_text(d) + " data=" + d[8:].hex(" ")
    if t == 0x15 and len(d) >= 4:
        ep, res, ln = struct.unpack("<BBH", d[:4])
        return f"ep=0x{ep:02X} result={res} len={ln}"
    if t == 0x19 and len(d) >= 2:
        return f"itf={d[0]} alt={d[1]}"
    if t == 0x1B and len(d) >= 12:
        p, b, m = struct.unpack("<III", d[:12])
        # restarts: appended later (firmware usb_dev.c iso_restart_if_stalled), absent in older logs
        restarts = f" restarts={struct.unpack_from('<I', d, 12)[0]}" if len(d) >= 16 else ""
        return f"packets={p} bytes={b} missed_frames={m}{restarts}"
    if t == 0x1D:
        name, _, rest = d.partition(b"\0")
        return f"MSC {name.decode(errors='backslashreplace')} {rest.hex(' ')}"
    if t == 0x20:
        return f"report_id={d[0]} lc=0x{d[1]:02X} " + d[2:].rstrip(b'\0').hex(" ") if len(d) >= 2 else d.hex(" ")
    if t == 0x21 and len(d) >= 4:
        rid, lc, ln = struct.unpack("<BBH", d[:4])
        return f"report_id={rid} lc=0x{lc:02X} payload={ln}"
    if t in (0x30, 0x31) and d:
        return iap_text(d)
    if t == 0x32 and d:
        if d[0] == 6 and len(d) >= 4:
            return f"unhandled {iaplib.command_name(d[1], d[2] << 8 | d[3])} [L{d[1]:02X} C{d[2] << 8 | d[3]:04X}]"
        return f"{IAP_ERR.get(d[0], d[0])}: {d[1:].hex(' ')}"
    if t == 0x33 and len(d) >= 5:
        k, v = struct.unpack("<BI", d[:5])
        return f"{IAP_STATE.get(k, k)}=0x{v:08X}"
    if t == 0x40 and len(d) >= 6:
        ev, trk, st = struct.unpack("<BIB", d[:6])
        if ev == 2:
            return f"seek track={trk} dir={ {1: 'forward', 0xFF: 'backward', 0: 'end'}.get(st, st) }"
        return f"{'track' if ev == 0 else 'state'} track={trk} state={['stopped', 'playing', 'paused'][st] if st < 3 else st}"
    if t == 0x60 and len(d) >= 5:
        ev, val = struct.unpack("<BI", d[:5])
        addr = ":".join(f"{b:02X}" for b in d[5:11]) if len(d) >= 11 else ""
        if ev == 13:
            return f"phone type={BT_PHONE.get(val >> 24, val >> 24)} did_source={val >> 16 & 0xFF} vendor=0x{val & 0xFFFF:04X}"
        if ev == 15:
            st = f" not accepted status=0x{val >> 8:02X}" if val >> 8 else ""
            return f"avrcp_cmd {BT_CMD.get(val & 0xFF, val & 0xFF)}{st}"
        if ev == 20:
            op = val & 0xFF
            return f"avrcp_result {AVRCP_OPERATION.get(op, hex(op))} {AVRCP_RESPONSE.get(val >> 8, val >> 8)}"
        return f"{BT_EVENT.get(ev, ev)} value={val}" + (f" addr={addr}" if addr else "")
    if t == 0x61 and len(d) >= 36:
        fin, fout, under, over, fmin, fmax, factor, bad, media, age = struct.unpack("<IIIIHHIIII", d[:36])
        age_s = "-" if age == 0xFFFFFFFF else f"{age}ms"
        return (f"in={fin} out={fout} underruns={under} overruns={over} fill={fmin}..{fmax} "
                f"factor={factor / 65536:.5f} sbc_bad={bad} media={media} media_age={age_s}")
    if t == 0x50 and len(d) >= 5:
        return f"event={d[0]} value={struct.unpack('<i', d[1:5])[0]}"
    return d.hex(" ")


IAP_TYPES = {0x03, 0x04, 0x05, 0x20, 0x21, 0x30, 0x31, 0x32, 0x33, 0x40}


def session_summary(s) -> str:
    recs = s["records"]
    dur = recs[-1]["rel"] if recs else 0
    counts = {}
    for r in recs:
        counts[r["type"]] = counts.get(r["type"], 0) + 1
    last_text = next((r["data"].decode(errors="backslashreplace") for r in reversed(recs) if r["type"] == 0x04), "")
    ended = "controlled reboot" if last_text.startswith("reboot") else "no shutdown record (power loss or still running)"
    return (f"session {s['id']}: fw={s['fw']} {config_text(s['config'])} duration={dur:.1f}s records={len(recs)} "
            f"iap_rx={counts.get(0x30, 0)} iap_tx={counts.get(0x31, 0)} setups={counts.get(0x11, 0)} "
            f"stalls={counts.get(0x17, 0)} end={ended} problems={len(s['problems'])}")


def iso_steady_missed(session):
    """Sums missed ISO frames over the 10 s stats intervals of a session.

    After a stream (re)start (USB_SET_ALT) the first two stats records only serve as baseline:
    the firmware writes one record right at the start, and the frame gap until the host's first
    IN token is counted as missed in the following interval (see docs/protocol.md, USB audio).
    Returns (intervals, missed)."""
    intervals = missed = 0
    prev, skip = None, 2
    for r in session["records"]:
        if r["type"] == 0x19:
            skip = 2
        elif r["type"] == 0x1B and len(r["data"]) >= 12:
            cur = struct.unpack_from("<III", r["data"])[2]
            if skip:
                skip -= 1
            else:
                intervals += 1
                missed += cur - prev
            prev = cur
    return intervals, missed


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("file")
    ap.add_argument("--session", type=int)
    ap.add_argument("--iap", action="store_true", help="only iAP/HID/marker related records")
    ap.add_argument("--summary", action="store_true")
    ap.add_argument("--replay", help="export accessory->iPod iAP packets as JSON for iapsim.py")
    ap.add_argument("--iso-check", action="store_true",
                    help="missed ISO frames outside stream starts in the last (or --session) session")
    args = ap.parse_args(argv)

    with open(args.file, "rb") as f:
        sessions = parse(f.read())
    if args.session is not None:
        sessions = [s for s in sessions if s["id"] == args.session]
    out = sys.stdout

    if args.iso_check:
        if not sessions:
            print("iso-check: no session", file=out)
            return 1
        intervals, missed = iso_steady_missed(sessions[-1])
        ok = intervals >= 3 and missed == 0
        print(f"iso-check session {sessions[-1]['id']}: intervals={intervals} missed={missed} "
              f"{'PASS' if ok else 'FAIL'}{' (need >= 3 intervals)' if intervals < 3 else ''}", file=out)
        return 0 if ok else 1

    if args.replay:
        export = []
        for s in sessions:
            pkts = [{"t": round(r["rel"], 6), "flags": r["data"][0], "payload": r["data"][1:].hex(),
                     "dir": "rx" if r["type"] == 0x30 else "tx"}
                    for r in s["records"] if r["type"] in (0x30, 0x31)]
            export.append({"session": s["id"], "config": config_text(s["config"]), "packets": pkts})
        with open(args.replay, "w") as f:
            json.dump(export, f, indent=1)
        print(f"exported {sum(len(e['packets']) for e in export)} packets from {len(export)} sessions to {args.replay}")
        return 0

    for s in sessions:
        print("=" * 100, file=out)
        print(session_summary(s), file=out)
        print(f"  build={s['build']} chip_reset=0x{s['chip_reset']:08X} reason={['boot', 'new session', 'after clear'][s['reason']] if s['reason'] < 3 else s['reason']}", file=out)
        for p in s["problems"]:
            print("  PROBLEM:", p, file=out)
        if args.summary:
            continue
        for r in s["records"]:
            if args.iap and r["type"] not in IAP_TYPES:
                continue
            name = TYPES.get(r["type"], f"0x{r['type']:02X}")
            print(f"{r['seq']:6d} {r['rel']:10.3f} {name:<13} {record_text(r)}", file=out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
