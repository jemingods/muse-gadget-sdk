# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Meeting recording (CONFIG_MUSE_MEETING_NOTES): the segment format core on
the host, and the hooks the firmware needs for it. The receiver's own tests
live in tools/meeting-notes/tests/."""

from __future__ import annotations

import os
import shlex
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components" / "muse"


class MeetingCore(unittest.TestCase):
    def test_core(self) -> None:
        with tempfile.TemporaryDirectory(prefix="meeting-") as name:
            exe = Path(name) / "a.out"
            cc = shlex.split(os.environ.get("CC", "cc"))
            cmd = [*cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                   *sanitizer_flags(), "-g",
                   "-I", str(MUSE), str(MUSE / "muse_meeting_core.c"),
                   str(ROOT / "tests" / "meeting_harness.c"),
                   "-o", str(exe)]
            r = subprocess.run(cmd, text=True, capture_output=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            r = subprocess.run([str(exe)], text=True, capture_output=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertEqual(r.stdout.strip(), "ok")

    def test_overlay_and_partition(self) -> None:
        overlay = (ROOT / "devices" / "sdkconfig.muse-meeting-notes").read_text()
        self.assertIn("CONFIG_MUSE_MEETING_NOTES=y", overlay)
        self.assertIn('CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions_muse_notes.csv"',
                      overlay)
        table = (ROOT / "partitions_muse_notes.csv").read_text()
        self.assertIn("notes,", table)
        self.assertIn("0x1000000, 15M", table)
        # The shared table every other board uses must not grow the partition:
        # 16 MB boards would not fit it.
        self.assertNotIn("notes,", (ROOT / "partitions_muse.csv").read_text())


if __name__ == "__main__":
    unittest.main()
