"""Host control tool for PicoPod.

Subcommands:
  bootsel              reboot a running iPod-mode Pico into BOOTSEL (HID debug packet)
  config-bin           write a config sector image (preset) for `picotool load -o 0x103F0000`
  presets              list presets known to this tool (must match firmware/src/config/config.c)
  list                 list Apple HID devices visible to Windows

The HID path only works when the iPod configuration is configuration #1 (preset "single"),
because Windows always selects the first configuration.
"""
import argparse
import struct
import sys

APPLE_VID = 0x05AC
CFG_SECTOR_ADDR = 0x103F0000
CFG_SECTOR_SIZE = 4096
SLOT_SIZE = 64
SLOT_MAGIC = 0x47464350  # "PCFG"
CONFIG_VERSION = 1

# (name, layout, hid_desc, pid, idps, ipod_auth, audio, wifi, req_identify_s) - see config.c
PRESETS = [
    ("gadget", 1, 0, 0x1297, 1, 0, 1, 1, 10),
    ("classic", 1, 0, 0x1261, 0, 0, 1, 1, 10),
    ("single", 0, 0, 0x1297, 1, 0, 1, 1, 10),
    ("applehid", 1, 1, 0x1297, 1, 0, 1, 1, 10),
    ("ipodauth", 1, 0, 0x1297, 1, 1, 1, 1, 10),
    ("pctest", 0, 0, 0x1261, 1, 0, 1, 1, 10),
]

BOOTSEL_MAGIC = bytes([0x00, 0xEE]) + b"PICO-BOOTSEL"


def crc16_ccitt(data: bytes, crc: int = 0xFFFF) -> int:
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


def config_struct(index: int, hid_override=None, log_ram_only=True) -> bytes:
    name, layout, hid_desc, pid, idps, ipod_auth, audio, wifi, reqid = PRESETS[index]
    if hid_override is not None:
        hid_desc = hid_override
    cfg = struct.pack("<BBBBHBBBBBB", CONFIG_VERSION, index, layout, hid_desc, pid, idps, ipod_auth, audio, wifi,
                      reqid, 1 if log_ram_only else 0)
    return cfg + bytes(32 - len(cfg))


def config_sector(index: int, seq: int = 1, hid_override=None, log_ram_only=True) -> bytes:
    body = struct.pack("<II", SLOT_MAGIC, seq) + config_struct(index, hid_override, log_ram_only)
    body += bytes(SLOT_SIZE - 2 - len(body))
    slot = body + struct.pack("<H", crc16_ccitt(body))
    return slot + b"\xff" * (CFG_SECTOR_SIZE - SLOT_SIZE)


def iap_packet(payload: bytes) -> bytes:
    """0x55, length, payload, checksum (oandrew/ipod packet.go)."""
    if len(payload) > 255:
        hdr = bytes([0x00]) + struct.pack(">H", len(payload))
    else:
        hdr = bytes([len(payload)])
    body = hdr + payload
    return b"\x55" + body + bytes([(-sum(body)) & 0xFF])


def open_hid():
    import hid  # hidapi
    devs = [d for d in hid.enumerate(APPLE_VID, 0) if d["usage_page"] == 0xFF00 or d["interface_number"] >= 0]
    if not devs:
        raise SystemExit("no Apple HID device found (is the Pico running preset 'single'?)")
    h = hid.device()
    h.open_path(devs[0]["path"])
    return h


def hid_send_frame(h, frame: bytes, out_reports):
    """Sends one frame using the smallest fitting OUT report (link control per hid.go)."""
    off = 0
    while off < len(frame):
        left = len(frame) - off
        rid, rlen = next(((i, l) for i, l in out_reports if l - 1 >= left), out_reports[-1])
        chunk = min(left, rlen - 1)
        if left > rlen - 1:
            lc = 0x02 if off == 0 else 0x03
        else:
            lc = 0x00 if off == 0 else 0x01
        report = bytes([rid, lc]) + frame[off:off + chunk]
        report += bytes(1 + rlen - len(report))
        h.write(report)
        off += chunk


FULLSPEED_OUT = [(5, 8), (6, 10), (7, 14), (8, 20), (9, 63)]


APPLE_OUT = [(13, 5), (14, 9), (15, 13), (16, 17), (17, 25), (18, 49), (19, 95), (20, 193), (21, 255)]


def cmd_bootsel(_args):
    """Sends the debug packet with both report tables; the one not matching the active
    report descriptor is rejected by Windows or ignored by the firmware."""
    h = open_hid()
    sent = 0
    try:
        for table in (FULLSPEED_OUT, APPLE_OUT):
            try:
                hid_send_frame(h, iap_packet(BOOTSEL_MAGIC), table)
                sent += 1
            except (OSError, ValueError):
                pass
    finally:
        h.close()
    if not sent:
        raise SystemExit("HID write failed")
    print("BOOTSEL request sent")


def cmd_config_bin(args):
    names = [p[0] for p in PRESETS]
    idx = names.index(args.preset) if args.preset in names else int(args.preset)
    with open(args.out, "wb") as f:
        f.write(config_sector(idx, hid_override=args.hid_desc, log_ram_only=not args.log))
    mode = " (flash log on)" if args.log else " (flash log off)"
    print(f"config sector for preset '{PRESETS[idx][0]}'{mode} -> {args.out} (load at 0x{CFG_SECTOR_ADDR:08X})")


def cmd_presets(_args):
    for i, p in enumerate(PRESETS):
        print(i, p[0], f"pid=0x{p[3]:04X} layout={p[1]} hid={p[2]} idps={p[4]} ipod_auth={p[5]}")


def cmd_list(_args):
    import hid
    for d in hid.enumerate(APPLE_VID, 0):
        print(f"{d['vendor_id']:04X}:{d['product_id']:04X} if={d['interface_number']} "
              f"usage_page=0x{d['usage_page']:04X} product={d['product_string']!r} path={d['path']!r}")


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("bootsel").set_defaults(func=cmd_bootsel)
    p = sub.add_parser("config-bin")
    p.add_argument("--preset", required=True)
    p.add_argument("--out", required=True)
    p.add_argument("--hid-desc", type=int, choices=[0, 1], help="override: 0 full speed, 1 Apple descriptor (dev tests)")
    p.add_argument("--log", action="store_true", help="enable the diagnostic flash log (default: off)")
    p.set_defaults(func=cmd_config_bin)
    sub.add_parser("presets").set_defaults(func=cmd_presets)
    sub.add_parser("list").set_defaults(func=cmd_list)
    args = ap.parse_args(argv)
    args.func(args)


if __name__ == "__main__":
    sys.exit(main())
