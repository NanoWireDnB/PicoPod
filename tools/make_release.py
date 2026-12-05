"""Builds the release UF2 files: firmware and config sector in one file.

  make_release.py <picopod.uf2> <out_dir>

Writes PicoPod.uf2 (flash log off) and PicoPod-log.uf2 (flash log on), USB profile "gadget".
Either file can be copied onto the RP2350 BOOTSEL drive; no tool is needed.

The firmware UF2 from the SDK starts with an RP2350-E10 workaround block (family "absolute"),
which is kept unchanged. The config sector blocks are appended to the rp2350-arm-s blocks and
the block numbers of that family are renumbered.
"""
import struct
import sys
from pathlib import Path

import picoctl

UF2_MAGIC0, UF2_MAGIC1, UF2_MAGIC_END = 0x0A324655, 0x9E5D5157, 0x0AB16F30
UF2_FLAG_FAMILY = 0x00002000
FAMILY_RP2350_ARM_S = 0xE48BFF59
BLOCK = 512
PAYLOAD = 256


def read_blocks(path: Path) -> list:
    data = path.read_bytes()
    if len(data) % BLOCK:
        raise ValueError(f"{path}: size is not a multiple of {BLOCK}")
    blocks = []
    for i in range(0, len(data), BLOCK):
        b = data[i:i + BLOCK]
        m0, m1, flags, addr, size, no, num, fam = struct.unpack("<8I", b[:32])
        if m0 != UF2_MAGIC0 or m1 != UF2_MAGIC1 or struct.unpack("<I", b[-4:])[0] != UF2_MAGIC_END:
            raise ValueError(f"{path}: invalid UF2 block {i // BLOCK}")
        blocks.append({"flags": flags, "addr": addr, "size": size, "fam": fam, "data": b[32:32 + size], "raw": b})
    return blocks


def pack_block(blk: dict, no: int, num: int) -> bytes:
    head = struct.pack("<8I", UF2_MAGIC0, UF2_MAGIC1, blk["flags"], blk["addr"], blk["size"], no, num, blk["fam"])
    body = blk["data"].ljust(476, b"\x00")
    return head + body + struct.pack("<I", UF2_MAGIC_END)


def build(firmware: list, config: bytes) -> bytes:
    """Firmware blocks plus config sector; renumbers the rp2350-arm-s family only."""
    cfg_blocks = [{"flags": UF2_FLAG_FAMILY, "addr": picoctl.CFG_SECTOR_ADDR + off, "size": PAYLOAD,
                   "fam": FAMILY_RP2350_ARM_S, "data": config[off:off + PAYLOAD]}
                  for off in range(0, len(config), PAYLOAD)]
    fw_main = [b for b in firmware if b["fam"] == FAMILY_RP2350_ARM_S]
    if not fw_main:
        raise ValueError("firmware UF2 contains no rp2350-arm-s blocks")
    if any(b["addr"] + b["size"] > picoctl.CFG_SECTOR_ADDR for b in fw_main):
        raise ValueError("firmware overlaps the config sector")
    main = fw_main + cfg_blocks
    out = [b["raw"] for b in firmware if b["fam"] != FAMILY_RP2350_ARM_S]   # E10 block, unchanged, first
    out += [pack_block(b, no, len(main)) for no, b in enumerate(main)]
    return b"".join(out)


def main(argv=None) -> int:
    argv = sys.argv[1:] if argv is None else argv
    if len(argv) != 2:
        print(__doc__)
        return 2
    fw_path, out_dir = Path(argv[0]), Path(argv[1])
    out_dir.mkdir(parents=True, exist_ok=True)
    firmware = read_blocks(fw_path)
    preset = [p[0] for p in picoctl.PRESETS].index("gadget")
    for name, log in (("PicoPod.uf2", False), ("PicoPod-log.uf2", True)):
        data = build(firmware, picoctl.config_sector(preset, log_ram_only=not log))
        (out_dir / name).write_bytes(data)
        print(f"{out_dir / name}: {len(data) // BLOCK} blocks (flash log {'on' if log else 'off'})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
