"""iAP1 helpers shared by the host tools (packet framing, HID report framing, names).

Framing rules ported from oandrew/ipod (MIT): packet.go, hid/hid.go, crc.go.
Command names: oandrew/ipod lingo definitions and Rockbox apps/iap comments.
"""
import struct

# HID report tables (id, length without report id) derived from the report descriptors.
FULLSPEED_IN = [(1, 12), (2, 14), (3, 20), (4, 63)]
FULLSPEED_OUT = [(5, 8), (6, 10), (7, 14), (8, 20), (9, 63)]
APPLE_IN = [(1, 5), (2, 9), (3, 13), (4, 17), (5, 25), (6, 49), (7, 95), (8, 193), (9, 257),
            (10, 385), (11, 513), (12, 767)]
APPLE_OUT = [(13, 5), (14, 9), (15, 13), (16, 17), (17, 25), (18, 49), (19, 95), (20, 193), (21, 255)]


def checksum(data: bytes) -> int:
    return (-sum(data)) & 0xFF


def build_packet(payload: bytes) -> bytes:
    if not payload:
        raise ValueError("empty payload")
    hdr = bytes([0x00]) + struct.pack(">H", len(payload)) if len(payload) > 255 else bytes([len(payload)])
    body = hdr + payload
    return b"\x55" + body + bytes([checksum(body)])


def parse_frame(frame: bytes):
    """Yields (payload or None, error string or None) for each packet in a frame."""
    i = 0
    while i < len(frame):
        if frame[i] != 0x55:
            i += 1
            continue
        p = i + 1
        if p + 2 > len(frame):
            return
        if frame[p] == 0x00:
            if p + 3 > len(frame):
                return
            off, ln = 3, struct.unpack(">H", frame[p + 1:p + 3])[0]
        else:
            off, ln = 1, frame[p]
        end = p + off + ln + 1
        if end > len(frame):
            yield None, "truncated"
            return
        if checksum(frame[p:end - 1]) != frame[end - 1]:
            yield None, "checksum"
        else:
            yield frame[p + off:p + off + ln], None
        i = end


def split_reports(frame: bytes, reports):
    """Fragments a frame into HID reports (hid.go Encoder, restricted to the given direction)."""
    out, off = [], 0
    while off < len(frame):
        left = len(frame) - off
        rid, rlen = next(((i, l) for i, l in reports if l - 1 >= left), max(reports, key=lambda r: r[1]))
        chunk = min(left, rlen - 1)
        if left > rlen - 1:
            lc = 0x02 if off == 0 else 0x03
        else:
            lc = 0x00 if off == 0 else 0x01
        rep = bytes([rid, lc]) + frame[off:off + chunk]
        out.append(rep + bytes(1 + rlen - len(rep)))
        off += chunk
    return out


class ReportAssembler:
    """Reassembles frames from reports (hid.go Decoder)."""

    def __init__(self, reports):
        self.lens = dict(reports)
        self.buf = bytearray()

    def feed(self, report: bytes):
        """Returns a complete frame or None."""
        rid, lc = report[0], report[1]
        n = min(len(report) - 2, self.lens.get(rid, len(report) - 1) - 1)
        data = report[2:2 + n]
        if lc in (0x00, 0x02):
            self.buf = bytearray()
        self.buf += data
        if lc in (0x00, 0x01):
            frame, self.buf = bytes(self.buf), bytearray()
            return frame
        return None


def split_command(payload: bytes, trx: bool):
    """Returns (lingo, cmd, trx id or None, data)."""
    lingo = payload[0]
    if lingo == 0x04:
        cmd, off = struct.unpack(">H", payload[1:3])[0], 3
    else:
        cmd, off = payload[1], 2
    t = None
    if trx and len(payload) >= off + 2:
        t = struct.unpack(">H", payload[off:off + 2])[0]
        off += 2
    return lingo, cmd, t, payload[off:]


def make_command(lingo: int, cmd: int, data: bytes = b"", trx=None) -> bytes:
    p = bytes([lingo]) + (struct.pack(">H", cmd) if lingo == 0x04 else bytes([cmd]))
    if trx is not None:
        p += struct.pack(">H", trx)
    return p + data


LINGO_NAMES = {0x00: "General", 0x02: "SimpleRemote", 0x03: "DisplayRemote", 0x04: "ExtInterface",
               0x05: "RFTransmitter", 0x07: "RFTuner", 0x0A: "DigitalAudio"}

COMMANDS = {
    0x00: {0x00: "RequestIdentify", 0x01: "Identify", 0x02: "ACK", 0x03: "RequestRemoteUIMode",
           0x04: "ReturnRemoteUIMode", 0x05: "EnterRemoteUIMode", 0x06: "ExitRemoteUIMode",
           0x07: "RequestiPodName", 0x08: "ReturniPodName", 0x09: "RequestiPodSoftwareVersion",
           0x0A: "ReturniPodSoftwareVersion", 0x0B: "RequestiPodSerialNum", 0x0C: "ReturniPodSerialNum",
           0x0D: "RequestiPodModelNum", 0x0E: "ReturniPodModelNum", 0x0F: "RequestLingoProtocolVersion",
           0x10: "ReturnLingoProtocolVersion", 0x11: "RequestTransportMaxPayloadSize",
           0x12: "ReturnTransportMaxPayloadSize", 0x13: "IdentifyDeviceLingoes",
           0x14: "GetDevAuthenticationInfo", 0x15: "RetDevAuthenticationInfo", 0x16: "AckDevAuthenticationInfo",
           0x17: "GetDevAuthenticationSignature", 0x18: "RetDevAuthenticationSignature",
           0x19: "AckDevAuthenticationStatus", 0x1A: "GetiPodAuthenticationInfo",
           0x1B: "RetiPodAuthenticationInfo", 0x1C: "AckiPodAuthenticationInfo",
           0x1D: "GetiPodAuthenticationSignature", 0x1E: "RetiPodAuthenticationSignature",
           0x1F: "AckiPodAuthenticationStatus", 0x23: "NotifyiPodStateChange", 0x24: "GetiPodOptions",
           0x25: "RetiPodOptions", 0x27: "GetAccessoryInfo", 0x28: "RetAccessoryInfo",
           0x29: "GetiPodPreferences", 0x2A: "RetiPodPreferences", 0x2B: "SetiPodPreferences",
           0x35: "GetUIMode", 0x36: "RetUIMode", 0x37: "SetUIMode", 0x38: "StartIDPS",
           0x39: "SetFIDTokenValues", 0x3A: "RetFIDTokenValueACKs", 0x3B: "EndIDPS", 0x3C: "IDPSStatus",
           0x3F: "OpenDataSessionForProtocol", 0x40: "CloseDataSession", 0x41: "DevACK",
           0x42: "DevDataTransfer", 0x43: "IPodDataTransfer", 0x46: "SetAccStatusNotification",
           0x47: "RetAccStatusNotification", 0x48: "AccessoryStatusNotification",
           0x49: "SetEventNotification", 0x4A: "IPodNotification", 0x4B: "GetiPodOptionsForLingo",
           0x4C: "RetiPodOptionsForLingo", 0x4D: "GetEventNotification", 0x4E: "RetEventNotification",
           0x4F: "GetSupportedEventNotification", 0x50: "CancelCommand",
           0x51: "RetSupportedEventNotification", 0x54: "SetAvailableCurrent",
           0x64: "RequestApplicationLaunch", 0x65: "GetNowPlayingFocusApp", 0x66: "RetNowPlayingFocusApp",
           0xEE: "PicoDebug"},
    0x02: {0x00: "ContextButtonStatus", 0x01: "ACK", 0x03: "VideoButtonStatus", 0x04: "AudioButtonStatus",
           0x0B: "iPodOutButtonStatus", 0x0C: "RotationInputStatus", 0x0D: "RadioButtonStatus",
           0x0E: "CameraButtonStatus", 0x0F: "RegisterDescriptor", 0x10: "SendHIDReportToiPod",
           0x11: "SendHIDReportToAcc", 0x12: "UnregisterDescriptor"},
    0x03: {0x00: "ACK", 0x01: "GetCurrentEQProfileIndex", 0x02: "RetCurrentEQProfileIndex",
           0x03: "SetCurrentEQProfileIndex", 0x04: "GetNumEQProfiles", 0x05: "RetNumEQProfiles",
           0x06: "GetIndexedEQProfileName", 0x07: "RetIndexedEQProfileName", 0x08: "SetRemoteEventNotification",
           0x09: "RemoteEventNotification", 0x0A: "GetRemoteEventStatus", 0x0B: "RetRemoteEventStatus",
           0x0C: "GetiPodStateInfo", 0x0D: "RetiPodStateInfo", 0x0E: "SetiPodStateInfo", 0x0F: "GetPlayStatus",
           0x10: "RetPlayStatus", 0x11: "SetCurrentPlayingTrack", 0x12: "GetIndexedPlayingTrackInfo",
           0x13: "RetIndexedPlayingTrackInfo", 0x14: "GetNumPlayingTracks", 0x15: "RetNumPlayingTracks",
           0x16: "GetArtworkFormats", 0x17: "RetArtworkFormats", 0x18: "GetTrackArtworkData",
           0x19: "RetTrackArtworkData", 0x1A: "GetPowerBatteryState", 0x1B: "RetPowerBatteryState",
           0x1C: "GetSoundCheckState", 0x1D: "RetSoundCheckState", 0x1E: "SetSoundCheckState",
           0x1F: "GetTrackArtworkTimes", 0x20: "RetTrackArtworkTimes"},
    0x04: {0x01: "ACK", 0x02: "GetCurrentPlayingTrackChapterInfo", 0x03: "ReturnCurrentPlayingTrackChapterInfo",
           0x04: "SetCurrentPlayingTrackChapter", 0x05: "GetCurrentPlayingTrackChapterPlayStatus",
           0x06: "ReturnCurrentPlayingTrackChapterPlayStatus", 0x07: "GetCurrentPlayingTrackChapterName",
           0x08: "ReturnCurrentPlayingTrackChapterName", 0x09: "GetAudiobookSpeed", 0x0A: "ReturnAudiobookSpeed",
           0x0B: "SetAudiobookSpeed", 0x0C: "GetIndexedPlayingTrackInfo", 0x0D: "ReturnIndexedPlayingTrackInfo",
           0x0E: "GetArtworkFormats", 0x0F: "RetArtworkFormats", 0x10: "GetTrackArtworkData",
           0x11: "RetTrackArtworkData", 0x12: "RequestProtocolVersion", 0x13: "ReturnProtocolVersion",
           0x14: "RequestiPodName", 0x15: "ReturniPodName", 0x16: "ResetDBSelection", 0x17: "SelectDBRecord",
           0x18: "GetNumberCategorizedDBRecords", 0x19: "ReturnNumberCategorizedDBRecords",
           0x1A: "RetrieveCategorizedDatabaseRecords", 0x1B: "ReturnCategorizedDatabaseRecord",
           0x1C: "GetPlayStatus", 0x1D: "ReturnPlayStatus", 0x1E: "GetCurrentPlayingTrackIndex",
           0x1F: "ReturnCurrentPlayingTrackIndex", 0x20: "GetIndexedPlayingTrackTitle",
           0x21: "ReturnIndexedPlayingTrackTitle", 0x22: "GetIndexedPlayingTrackArtistName",
           0x23: "ReturnIndexedPlayingTrackArtistName", 0x24: "GetIndexedPlayingTrackAlbumName",
           0x25: "ReturnIndexedPlayingTrackAlbumName", 0x26: "SetPlayStatusChangeNotification",
           0x27: "PlayStatusChangeNotification", 0x28: "PlayCurrentSelection", 0x29: "PlayControl",
           0x2A: "GetTrackArtworkTimes", 0x2B: "RetTrackArtworkTimes", 0x2C: "GetShuffle",
           0x2D: "ReturnShuffle", 0x2E: "SetShuffle", 0x2F: "GetRepeat", 0x30: "ReturnRepeat",
           0x31: "SetRepeat", 0x32: "SetDisplayImage", 0x33: "GetMonoDisplayImageLimits",
           0x34: "ReturnMonoDisplayImageLimits", 0x35: "GetNumPlayingTracks", 0x36: "ReturnNumPlayingTracks",
           0x37: "SetCurrentPlayingTrack", 0x38: "SelectSortDBRecord", 0x39: "GetColorDisplayImageLimits",
           0x3A: "ReturnColorDisplayImageLimits", 0x3B: "ResetDBSelectionHierarchy"},
    0x0A: {0x00: "AccAck", 0x01: "iPodAck", 0x02: "GetAccSampleRateCaps", 0x03: "RetAccSampleRateCaps",
           0x04: "TrackNewAudioAttributes", 0x05: "SetVideoDelay"},
}

ACK_STATUS = {0x00: "OK", 0x01: "UnknownDB", 0x02: "CmdFailed", 0x03: "NoResource", 0x04: "BadParam",
              0x05: "UnknownID", 0x06: "Pending", 0x07: "NotAuthenticated", 0x08: "BadAuthVersion"}


def command_name(lingo: int, cmd: int) -> str:
    name = COMMANDS.get(lingo, {}).get(cmd)
    return name or f"L{lingo:02X}/C{cmd:04X}?"


def describe(lingo: int, cmd: int, data: bytes) -> str:
    """Short human readable detail for common commands."""
    try:
        if cmd == (0x0001 if lingo == 0x04 else 0x02 if lingo == 0x00 else 0x01 if lingo in (0x02, 0x0A) else 0x00) \
                and lingo in (0x00, 0x02, 0x03, 0x04, 0x0A) and data:
            st = ACK_STATUS.get(data[0], f"0x{data[0]:02X}")
            acked = struct.unpack(">H", data[1:3])[0] if lingo == 0x04 and len(data) >= 3 else (data[1] if len(data) > 1 else 0)
            return f"status={st} for {command_name(lingo, acked)}"
        if lingo == 0x00 and cmd == 0x13 and len(data) >= 12:
            lingoes, opts, dev = struct.unpack(">III", data[:12])
            bits = [LINGO_NAMES.get(i, str(i)) for i in range(32) if lingoes >> i & 1]
            return f"lingoes={'|'.join(bits)} options=0x{opts:08X} device_id=0x{dev:08X}"
        if lingo == 0x00 and cmd == 0x15 and len(data) >= 2:
            return f"auth v{data[0]}.{data[1]}" + (f" section {data[2]}/{data[3]} ({len(data) - 4} bytes)" if len(data) >= 4 else "")
        texts = {(0x04, 0x15), (0x04, 0x21), (0x04, 0x23), (0x04, 0x25), (0x00, 0x08), (0x00, 0x0C)}
        if (lingo, cmd) in texts:
            return repr(data.rstrip(b"\0").decode("utf-8", "replace"))
        if (lingo, cmd) == (0x04, 0x1B) and len(data) >= 4:
            return f"#{struct.unpack('>I', data[:4])[0]} {data[4:].rstrip(b'\\0').decode('utf-8', 'replace')!r}"
        if (lingo, cmd) == (0x04, 0x1D) and len(data) >= 9:
            ln, pos, state = struct.unpack(">IIB", data[:9])
            return f"length={ln}ms pos={pos}ms state={state}"
        if (lingo, cmd) == (0x04, 0x29) and data:
            return f"cmd=0x{data[0]:02X}"
    except (struct.error, IndexError):
        pass
    return ""
