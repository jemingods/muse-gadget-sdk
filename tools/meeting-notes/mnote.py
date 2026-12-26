#!/usr/bin/env python3
"""Meeting-notes receiver and segment tools (Phase 1).

Device side (esp32/components/muse/muse_meeting.c) records Opus packets to
segment files and POSTs each segment here after recording stops. This tool
validates and stores the segments, muxes them into an Ogg Opus file any
player/ffmpeg can decode, optionally transcribes, and writes a fixed-format
summary skeleton for Muse (or a human) to finish.

Segment file format (64-byte little-endian header, then fixed 40-byte Opus
packets, 16 kHz mono, 20 ms frames, 16 kb/s CELT):
    magic "MNOTE001" | version u16=1 | header_len u16=64 |
    session_id 16 bytes | segment_index u32 | start_unix_ms i64 (0=unknown) |
    sample_rate u32 | channels u8 | frame_ms u8 | packet_bytes u16 |
    packet_count u32 (0xFFFFFFFF = derive from file size) | reserved zeros

Stdlib only. See README.md in this directory.
"""
import argparse
import hashlib
import json
import os
import re
import struct
import subprocess
import sys
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

MAGIC = b"MNOTE001"
HEADER = struct.Struct("<8sHH16sIqIBBHI")  # 8+2+2+16+4+8+4+1+1+2+4 = 52
HEADER_LEN = 64
PACKET_BYTES = 40
FRAME_SAMPLES = 320  # 20 ms at 16 kHz
SESSION_RE = re.compile(r"^[0-9a-f]{32}$")


class SegmentError(ValueError):
    pass


def parse_segment(data: bytes) -> dict:
    """Validate one segment file's bytes; return its metadata + packets."""
    if len(data) < HEADER_LEN:
        raise SegmentError(f"segment too short: {len(data)} bytes")
    (magic, version, header_len, session, index, start_ms, rate,
     channels, frame_ms, packet_bytes, packet_count) = HEADER.unpack_from(data)
    if magic != MAGIC:
        raise SegmentError("bad magic")
    if version != 1:
        raise SegmentError(f"unsupported version {version}")
    if header_len != HEADER_LEN:
        raise SegmentError(f"unsupported header_len {header_len}")
    if rate != 16000 or channels != 1 or frame_ms != 20 or packet_bytes != PACKET_BYTES:
        raise SegmentError(
            f"unsupported stream: rate={rate} ch={channels} frame_ms={frame_ms} "
            f"packet_bytes={packet_bytes}")
    body = len(data) - HEADER_LEN
    if body % PACKET_BYTES:
        raise SegmentError(f"body {body} is not a whole number of packets")
    derived = body // PACKET_BYTES
    if packet_count != 0xFFFFFFFF and packet_count != derived:
        raise SegmentError(f"packet_count {packet_count} != derived {derived}")
    return {
        "session_id": session.hex(),
        "index": index,
        "start_unix_ms": start_ms,
        "sample_rate": rate,
        "packet_count": derived,
        "packets": [data[HEADER_LEN + i * PACKET_BYTES:
                          HEADER_LEN + (i + 1) * PACKET_BYTES]
                    for i in range(derived)],
    }


def make_segment(session_id: str, index: int, packets, start_unix_ms: int = 0) -> bytes:
    """Build a segment file (used by tests; the device writes the same)."""
    head = HEADER.pack(MAGIC, 1, HEADER_LEN, bytes.fromhex(session_id), index,
                       start_unix_ms, 16000, 1, 20, PACKET_BYTES, len(packets))
    return head + b"\0" * (HEADER_LEN - len(head)) + b"".join(packets)


# --- Ogg Opus muxing (pure Python; RFC 3533 + RFC 7845) --------------------

_OGG_CRC_TABLE = []
for _i in range(256):
    _r = _i << 24
    for _ in range(8):
        _r = ((_r << 1) ^ 0x04C11DB7) & 0xFFFFFFFF if _r & 0x80000000 else (_r << 1) & 0xFFFFFFFF
    _OGG_CRC_TABLE.append(_r)


def _ogg_crc(data: bytes) -> int:
    crc = 0
    for b in data:
        crc = ((crc << 8) & 0xFFFFFFFF) ^ _OGG_CRC_TABLE[((crc >> 24) ^ b) & 0xFF]
    return crc


def _ogg_page(serial: int, seq: int, granule: int, packets, bos=False, eos=False) -> bytes:
    flags = (0x02 if bos else 0) | (0x04 if eos else 0)
    segments = []
    for pkt in packets:
        n = len(pkt)
        while n >= 255:
            segments.append(255)
            n -= 255
        segments.append(n)
    header = struct.pack("<4sBBqIIIB", b"OggS", 0, flags, granule, serial, seq,
                         0, len(segments)) + bytes(segments)
    page = header + b"".join(packets)
    crc = _ogg_crc(page)
    return page[:22] + struct.pack("<I", crc) + page[26:]


def mux_ogg_opus(packets, serial: int = 0x4D4E4F54) -> bytes:
    """Wrap raw 40-byte Opus packets in an Ogg Opus stream."""
    head = b"OpusHead" + struct.pack("<BBHIhB", 1, 1, 0, 16000, 0, 0)
    vendor = b"muse-meeting-notes"
    tags = b"OpusTags" + struct.pack("<I", len(vendor)) + vendor + struct.pack("<I", 0)
    pages = [_ogg_page(serial, 0, 0, [head], bos=True),
             _ogg_page(serial, 1, 0, [tags])]
    seq = 2
    granule = 0
    per_page = 50  # 1 second of audio per page
    for i in range(0, len(packets), per_page):
        chunk = packets[i:i + per_page]
        granule += len(chunk) * FRAME_SAMPLES
        pages.append(_ogg_page(serial, seq, granule, chunk,
                               eos=(i + per_page >= len(packets))))
        seq += 1
    if not packets:
        pages.append(_ogg_page(serial, seq, 0, [], eos=True))
    return b"".join(pages)


# --- Assembly, transcription, summary --------------------------------------

def assemble_session(session_dir: Path) -> dict:
    """Validate all segments in a session dir and write session.ogg.

    Returns {session_id, segments, packets, seconds, missing, ogg}.
    Raises SegmentError on a corrupt segment; missing indices are reported,
    not raised, so a partial upload still yields what arrived.
    """
    files = sorted(session_dir.glob("*.mnote"))
    if not files:
        raise SegmentError(f"no segments in {session_dir}")
    segs = {}
    session_id = None
    for f in files:
        seg = parse_segment(f.read_bytes())
        if session_id is None:
            session_id = seg["session_id"]
        elif seg["session_id"] != session_id:
            raise SegmentError(f"{f.name}: session mismatch")
        if seg["index"] in segs:
            raise SegmentError(f"duplicate segment index {seg['index']}")
        segs[seg["index"]] = seg
    indices = sorted(segs)
    missing = [i for i in range(indices[-1] + 1) if i not in segs]
    packets = [p for i in indices for p in segs[i]["packets"]]
    serial = int.from_bytes(hashlib.sha256(bytes.fromhex(session_id)).digest()[:4], "little")
    ogg_path = session_dir / "session.ogg"
    ogg_path.write_bytes(mux_ogg_opus(packets, serial=serial))
    return {
        "session_id": session_id,
        "segments": len(indices),
        "packets": len(packets),
        "seconds": len(packets) * 0.02,
        "missing": missing,
        "ogg": str(ogg_path),
        "start_unix_ms": segs[indices[0]]["start_unix_ms"],
    }


def transcribe(ogg_path: Path, out_txt: Path) -> str:
    """Best-effort transcription. Returns a status string; never fakes text."""
    cmd = os.environ.get("MNOTE_TRANSCRIBE_CMD")
    if cmd:
        argv = [a.replace("{input}", str(ogg_path)) for a in cmd.split()]
        if "{input}" not in cmd:
            argv.append(str(ogg_path))
        try:
            r = subprocess.run(argv, capture_output=True, text=True, timeout=3600)
        except (OSError, subprocess.TimeoutExpired) as e:
            return f"external transcriber failed: {e}"
        if r.returncode != 0:
            return f"external transcriber exited {r.returncode}: {r.stderr.strip()[:300]}"
        out_txt.write_text(r.stdout, encoding="utf-8")
        return "transcribed by MNOTE_TRANSCRIBE_CMD"
    try:
        from faster_whisper import WhisperModel  # type: ignore
    except ImportError:
        return ("not transcribed: faster-whisper is not installed and "
                "MNOTE_TRANSCRIBE_CMD is not set")
    wav = ogg_path.with_suffix(".wav")
    ff = subprocess.run(["ffmpeg", "-y", "-i", str(ogg_path), "-ar", "16000",
                         "-ac", "1", str(wav)], capture_output=True, text=True)
    if ff.returncode != 0:
        return f"ffmpeg decode failed: {ff.stderr.strip()[-300:]}"
    model = WhisperModel(os.environ.get("MNOTE_WHISPER_MODEL", "small"),
                         device="cpu", compute_type="int8")
    segments, _info = model.transcribe(
        str(wav), language="zh",
        initial_prompt="會議逐字稿。專有名詞：SyRS、SRS、Jira、RD、PM。")
    lines = [f"[{int(s.start)//60:02d}:{int(s.start)%60:02d}] {s.text.strip()}"
             for s in segments]
    out_txt.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return "transcribed by faster-whisper"


def summarize(transcript: str, meta: dict, status: str) -> str:
    """Fixed-format summary draft. Heuristic extraction only, clearly marked;
    Muse or a human confirms decisions/owners/deadlines."""
    decisions, todos, questions, flags = [], [], [], []
    for raw in transcript.splitlines():
        line = raw.strip()
        if not line:
            continue
        if re.search(r"jira|syrs|srs", line, re.I):
            flags.append(line)
        if re.search(r"決定|決議|定案|就這樣|採用", line):
            decisions.append(line)
        elif re.search(r"待辦|負責|期限|跟進|追蹤|action item|todo", line, re.I):
            todos.append(line)
        elif re.search(r"問題|待確認|不確定|？|\?", line):
            questions.append(line)

    def block(items, empty):
        return "\n".join(f"- {i}" for i in items) if items else f"- （{empty}）"

    when = (time.strftime("%Y-%m-%d %H:%M", time.localtime(meta["start_unix_ms"] / 1000))
            if meta.get("start_unix_ms") else "未知（裝置未同步時間）")
    mins, secs = divmod(int(meta.get("seconds", 0)), 60)
    missing = meta.get("missing") or []
    return f"""# 會議紀錄（草稿，待確認）

- 時間：{when}
- 時長：{mins} 分 {secs} 秒（{meta.get('segments', '?')} 段{('，缺段 ' + str(missing)) if missing else ''}）
- Session：`{meta.get('session_id', '?')}`
- 轉錄狀態：{status}
- 說明：以下分類是關鍵字啟發式草稿，不是確認過的結論；決策、負責人與期限請由 Muse 或人工核對逐字稿後定稿。

## 決策
{block(decisions, '逐字稿中未偵測到決策句')}

## 待辦（含負責人、期限）
{block(todos, '逐字稿中未偵測到待辦句；定稿時逐項補負責人與期限')}

## 未決問題
{block(questions, '逐字稿中未偵測到未決問題')}

## 需開 Jira 或影響 SyRS-SRS 的項目
{block(flags, '未偵測到 Jira / SyRS / SRS 相關句')}

## 逐字稿
{transcript.strip() if transcript.strip() else '（無逐字稿，見上方轉錄狀態）'}
"""


def finalize(session_dir: Path) -> dict:
    """Assemble + transcribe + summary for one session directory."""
    meta = assemble_session(session_dir)
    transcript_path = session_dir / "transcript.txt"
    status = transcribe(Path(meta["ogg"]), transcript_path)
    transcript = (transcript_path.read_text(encoding="utf-8")
                  if transcript_path.exists() else "")
    (session_dir / "summary.md").write_text(
        summarize(transcript, meta, status), encoding="utf-8")
    meta["transcription"] = status
    meta["summary"] = str(session_dir / "summary.md")
    return meta


# --- HTTP receiver ----------------------------------------------------------

def make_handler(storage: Path, token: str):
    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt, *args):
            sys.stderr.write("mnote: " + fmt % args + "\n")

        def _reply(self, code, obj):
            body = json.dumps(obj).encode()
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self):
            if self.path == "/health":
                self._reply(200, {"ok": True})
            else:
                self._reply(404, {"ok": False, "error": "not found"})

        def do_POST(self):
            if token and self.headers.get("Authorization") != f"Bearer {token}":
                return self._reply(401, {"ok": False, "error": "bad token"})
            session = (self.headers.get("X-Mnote-Session") or "").lower()
            if not SESSION_RE.match(session):
                return self._reply(400, {"ok": False, "error": "bad X-Mnote-Session"})
            try:
                index = int(self.headers.get("X-Mnote-Segment", ""))
                length = int(self.headers.get("Content-Length", ""))
            except ValueError:
                return self._reply(400, {"ok": False, "error": "bad segment/length"})
            if index < 0 or length <= 0 or length > 4 * 1024 * 1024:
                return self._reply(400, {"ok": False, "error": "segment out of range"})
            data = self.rfile.read(length)
            try:
                seg = parse_segment(data)
            except SegmentError as e:
                return self._reply(400, {"ok": False, "error": str(e)})
            if seg["session_id"] != session or seg["index"] != index:
                return self._reply(400, {"ok": False, "error": "header/body mismatch"})
            sdir = storage / session
            sdir.mkdir(parents=True, exist_ok=True)
            tmp = sdir / f".{index:04d}.tmp"
            tmp.write_bytes(data)
            tmp.replace(sdir / f"{session}_{index:04d}.mnote")  # idempotent re-upload
            received = len(list(sdir.glob("*.mnote")))
            total = self.headers.get("X-Mnote-Total")
            final = self.headers.get("X-Mnote-Final") == "1"
            result = {"ok": True, "session": session, "segment": index,
                      "received": received, "complete": False}
            if final and total and received >= int(total):
                try:
                    meta = finalize(sdir)
                    result.update(complete=not meta["missing"], missing=meta["missing"],
                                  summary=meta["summary"],
                                  transcription=meta["transcription"])
                except SegmentError as e:
                    return self._reply(500, {"ok": False, "error": str(e)})
            self._reply(200, result)

    return Handler


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("serve", help="run the upload receiver")
    s.add_argument("--host", default="127.0.0.1")
    s.add_argument("--port", type=int, default=8765)
    s.add_argument("--storage", default="meeting-notes-data")
    a = sub.add_parser("assemble", help="assemble one session directory")
    a.add_argument("session_dir")
    z = sub.add_parser("summarize", help="summary draft from a transcript file")
    z.add_argument("transcript")
    args = ap.parse_args(argv)

    if args.cmd == "serve":
        token = os.environ.get("MNOTE_TOKEN", "")
        if not token and args.host not in ("127.0.0.1", "localhost", "::1"):
            print("refusing to serve beyond localhost without MNOTE_TOKEN",
                  file=sys.stderr)
            return 2
        if not token:
            print("warning: no MNOTE_TOKEN; localhost only, uploads unauthenticated",
                  file=sys.stderr)
        storage = Path(args.storage)
        storage.mkdir(parents=True, exist_ok=True)
        srv = ThreadingHTTPServer((args.host, args.port), make_handler(storage, token))
        print(f"mnote receiver on http://{args.host}:{args.port}/upload "
              f"storage={storage}", file=sys.stderr)
        srv.serve_forever()
    elif args.cmd == "assemble":
        print(json.dumps(finalize(Path(args.session_dir)), ensure_ascii=False, indent=2))
    elif args.cmd == "summarize":
        text = Path(args.transcript).read_text(encoding="utf-8")
        print(summarize(text, {}, "from transcript file"))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
