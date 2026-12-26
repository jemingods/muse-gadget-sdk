import json
import struct
import sys
import tempfile
import threading
import unittest
import urllib.request
from http.server import ThreadingHTTPServer
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
import mnote  # noqa: E402

SESSION = "0123456789abcdef0123456789abcdef"
PKT = bytes([0xB8]) + bytes(39)  # TOC + CELT payload shape; content opaque here


class SegmentTest(unittest.TestCase):
    def test_roundtrip(self):
        data = mnote.make_segment(SESSION, 3, [PKT] * 50, start_unix_ms=1700000000000)
        seg = mnote.parse_segment(data)
        self.assertEqual(seg["session_id"], SESSION)
        self.assertEqual(seg["index"], 3)
        self.assertEqual(seg["packet_count"], 50)
        self.assertEqual(seg["start_unix_ms"], 1700000000000)

    def test_bad_magic_and_truncation(self):
        with self.assertRaises(mnote.SegmentError):
            mnote.parse_segment(b"NOPE" + bytes(100))
        with self.assertRaises(mnote.SegmentError):
            mnote.parse_segment(mnote.make_segment(SESSION, 0, [PKT])[:-1])
        with self.assertRaises(mnote.SegmentError):
            mnote.parse_segment(b"short")


class OggTest(unittest.TestCase):
    def test_pages_crc_and_granule(self):
        ogg = mnote.mux_ogg_opus([PKT] * 120)
        pos, seqs, granules = 0, [], []
        while pos < len(ogg):
            self.assertEqual(ogg[pos:pos + 4], b"OggS")
            granule, _serial, seq, crc, nseg = struct.unpack_from("<qIIIB", ogg, pos + 6)
            seg_table = ogg[pos + 27:pos + 27 + nseg]
            page_len = 27 + nseg + sum(seg_table)
            page = bytearray(ogg[pos:pos + page_len])
            page[22:26] = b"\0\0\0\0"
            self.assertEqual(mnote._ogg_crc(bytes(page)), crc)
            seqs.append(seq)
            granules.append(granule)
            pos += page_len
        self.assertEqual(seqs, list(range(len(seqs))))
        self.assertEqual(granules[-1], 120 * 320)  # 120 packets x 320 samples
        self.assertIn(b"OpusHead", ogg)
        self.assertIn(b"OpusTags", ogg)


class AssembleTest(unittest.TestCase):
    def test_missing_segment_reported(self):
        with tempfile.TemporaryDirectory() as d:
            sdir = Path(d)
            (sdir / f"{SESSION}_0000.mnote").write_bytes(
                mnote.make_segment(SESSION, 0, [PKT] * 10))
            (sdir / f"{SESSION}_0002.mnote").write_bytes(
                mnote.make_segment(SESSION, 2, [PKT] * 10))
            meta = mnote.assemble_session(sdir)
            self.assertEqual(meta["missing"], [1])
            self.assertEqual(meta["packets"], 20)
            self.assertTrue((sdir / "session.ogg").exists())


class SummaryTest(unittest.TestCase):
    def test_fixed_sections(self):
        text = ("我們決定採用方案 A。\n這個待辦由小明負責，期限週五。\n"
                "還有一個問題待確認。\n這個要開 Jira，也影響 SyRS。\n")
        out = mnote.summarize(text, {"session_id": SESSION, "seconds": 65,
                                     "segments": 2, "missing": []}, "test")
        for head in ("## 決策", "## 待辦（含負責人、期限）", "## 未決問題",
                     "## 需開 Jira 或影響 SyRS-SRS 的項目", "## 逐字稿"):
            self.assertIn(head, out)
        self.assertIn("方案 A", out)


class ReceiverTest(unittest.TestCase):
    def test_upload_flow_and_token(self):
        with tempfile.TemporaryDirectory() as d:
            srv = ThreadingHTTPServer(("127.0.0.1", 0),
                                      mnote.make_handler(Path(d), "sekrit"))
            t = threading.Thread(target=srv.serve_forever, daemon=True)
            t.start()
            base = f"http://127.0.0.1:{srv.server_address[1]}/upload"

            def post(index, final=False, token="sekrit"):
                body = mnote.make_segment(SESSION, index, [PKT] * 25)
                req = urllib.request.Request(base, data=body, method="POST")
                req.add_header("Authorization", f"Bearer {token}")
                req.add_header("X-Mnote-Session", SESSION)
                req.add_header("X-Mnote-Segment", str(index))
                if final:
                    req.add_header("X-Mnote-Final", "1")
                    req.add_header("X-Mnote-Total", "2")
                with urllib.request.urlopen(req) as r:
                    return json.loads(r.read())

            with self.assertRaises(urllib.error.HTTPError) as cm:
                post(0, token="wrong")
            self.assertEqual(cm.exception.code, 401)
            self.assertFalse(post(0)["complete"])
            done = post(1, final=True)
            self.assertTrue(done["complete"])
            sdir = Path(d) / SESSION
            self.assertTrue((sdir / "session.ogg").exists())
            self.assertTrue((sdir / "summary.md").exists())
            srv.shutdown()


if __name__ == "__main__":
    unittest.main()
