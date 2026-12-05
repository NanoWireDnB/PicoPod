"""Host-only unit tests (no hardware): iAP framing and log decoding."""
import struct
import unittest

import iaplib
import plog


class FramingTest(unittest.TestCase):
    # Known packets documented in Rockbox apps/iap/iap-lingo0.c (IdentifyDeviceLingoes captures)
    KNOWN = [
        "55 0E 00 13 00 00 00 3D 00 00 00 04 00 00 00 00 9E",
        "55 0E 00 13 00 00 00 35 00 00 00 04 00 00 00 00 A6",
        "55 0E 00 13 00 00 00 8D 00 00 00 0E 00 00 00 03 41",
    ]

    def test_known_packets(self):
        for k in self.KNOWN:
            raw = bytes.fromhex(k)
            (payload, err), = list(iaplib.parse_frame(raw))
            self.assertIsNone(err)
            self.assertEqual(iaplib.build_packet(payload), raw)

    def test_large_packet(self):
        payload = bytes([0x00, 0x15]) + bytes(range(256)) * 2
        pkt = iaplib.build_packet(payload)
        self.assertEqual(pkt[1:4], b"\x00" + struct.pack(">H", len(payload)))
        self.assertEqual(list(iaplib.parse_frame(pkt)), [(payload, None)])

    def test_checksum_error(self):
        raw = bytearray.fromhex(self.KNOWN[0])
        raw[-1] ^= 1
        self.assertEqual(list(iaplib.parse_frame(bytes(raw)))[0][1], "checksum")

    def test_report_roundtrip(self):
        for reports_out in (iaplib.FULLSPEED_OUT, iaplib.APPLE_OUT):
            for n in (3, 11, 62, 63, 200, 700):
                frame = iaplib.build_packet(bytes([0x04, 0x00, 0x21]) + bytes(n))
                reps = iaplib.split_reports(frame, reports_out)
                asm = iaplib.ReportAssembler(reports_out)
                out = [asm.feed(r) for r in reps]
                self.assertEqual(out[-1][:len(frame)], frame)
                self.assertTrue(all(o is None for o in out[:-1]))
                ids = dict(reports_out)
                for r in reps:
                    self.assertEqual(len(r), 1 + ids[r[0]])

    def test_link_control_sequence(self):
        reps = iaplib.split_reports(bytes(200), iaplib.FULLSPEED_OUT)
        self.assertEqual([r[1] for r in reps], [0x02, 0x03, 0x03, 0x01])


class LogTest(unittest.TestCase):
    @staticmethod
    def record(typ, payload, seq, t_us=1000):
        hdr = struct.pack("<BBHIH", 0xA7, typ, len(payload), t_us, seq)
        crc = plog.crc16(hdr + payload)
        return hdr + struct.pack("<H", crc) + payload

    def session(self, sid):
        p = struct.pack("<4sHHIII32s24s32s", b"PLOG", 1, 0, sid, 0, 0, b"test", b"build", bytes(32))
        return self.record(0x01, p, 0)

    def test_sessions_and_torn_record(self):
        s1 = self.session(1) + self.record(0x04, b"hello", 1) + self.record(0x04, b"world", 2)
        torn = self.record(0x04, b"lost", 3)[:7]
        img = s1 + torn
        img += b"\xff" * (256 - len(img) % 256)
        img += self.session(2) + self.record(0x30, bytes([0, 0x00, 0x13]) + bytes(12), 1)
        img += b"\xff" * 512
        sessions = plog.parse(img)
        self.assertEqual([s["id"] for s in sessions], [1, 2])
        self.assertEqual(len(sessions[0]["records"]), 3)
        self.assertEqual(len(sessions[0]["problems"]), 1)
        self.assertIn("IdentifyDeviceLingoes", plog.record_text(sessions[1]["records"][1]))

    def test_player_events(self):
        img = self.session(1)
        for i, (ev, val) in enumerate([(1, 1), (2, 1), (2, 0xFF), (2, 0)], 1):
            img += self.record(0x40, struct.pack("<BIB", ev, 2, val), i)
        texts = [plog.record_text(r) for r in plog.parse(img + b"\xff" * 256)[0]["records"][1:]]
        self.assertEqual(texts, ["state track=2 state=playing", "seek track=2 dir=forward",
                                 "seek track=2 dir=backward", "seek track=2 dir=end"])

    def test_bt_records(self):
        addr = bytes([0x11, 0x22, 0x33, 0x44, 0x55, 0x66])
        img = self.session(1)
        img += self.record(0x60, struct.pack("<BI", 2, 0x41) + addr, 1)
        img += self.record(0x60, struct.pack("<BI", 4, 44100), 2)
        img += self.record(0x60, struct.pack("<BI", 13, 2 << 24 | 1 << 16 | 0x004C), 2)
        img += self.record(0x60, struct.pack("<BI", 15, 0x0C03), 2)
        img += self.record(0x61, struct.pack("<IIIIHHIIII", 1000, 900, 5, 0, 2600, 3500, 0x10020, 1, 77, 12), 3)
        texts = [plog.record_text(r) for r in plog.parse(img + b"\xff" * 256)[0]["records"][1:]]
        self.assertEqual(texts, [
            "connected value=65 addr=11:22:33:44:55:66",
            "codec_rate value=44100",
            "phone type=apple did_source=1 vendor=0x004C",
            "avrcp_cmd next not accepted status=0x0C",
            "in=1000 out=900 underruns=5 overruns=0 fill=2600..3500 factor=1.00049 sbc_bad=1 media=77 media_age=12ms",
        ])

    def test_time_wrap(self):
        img = self.session(1) + self.record(0x04, b"a", 1, 0xFFFFFF00) + self.record(0x04, b"b", 2, 0x100)
        recs = plog.parse(img + b"\xff" * 256)[0]["records"]
        self.assertAlmostEqual(recs[2]["time"] - recs[1]["time"], 0x200 / 1e6)


if __name__ == "__main__":
    unittest.main()
