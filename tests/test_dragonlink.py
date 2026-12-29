"""The menu bar item (malum-kext/tools/dragonlink): its protocol, and that its programs and installer build."""
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TOOL = ROOT / "malum-kext/tools/dragonlink"
FLAGS = [shutil.which("clang++") or "c++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-O1"]


class Dragonlink(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.exe = str(Path(self.tmp.name) / "exe")

    def test_protocol(self):
        subprocess.run([*FLAGS, "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        str(ROOT / "tests/dragonlink_driver.cpp"), "-o", self.exe], check=True)
        r = subprocess.run([self.exe], capture_output=True, text=True, timeout=60)
        self.assertEqual((r.returncode, r.stdout), (0, "dragonlink: OK\n"), r.stderr)

    def test_installer(self):
        subprocess.run(["sh", "-n", str(TOOL / "install.sh")], check=True)

    @unittest.skipUnless(sys.platform == "darwin", "needs macOS frameworks")
    def test_programs(self):
        subprocess.run([*FLAGS, str(TOOL / "dragonlinkd.cpp"), "-o", self.exe], check=True)
        self.assertEqual(subprocess.run([self.exe], capture_output=True).returncode, 77)  # not as root
        subprocess.run([*FLAGS, "-fobjc-arc", str(TOOL / "dragonlink-menu.mm"), "-framework", "AppKit", "-framework", "IOKit",
                        "-o", self.exe], check=True)


if __name__ == "__main__":
    unittest.main()
