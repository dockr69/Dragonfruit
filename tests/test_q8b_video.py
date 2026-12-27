"""The Q8B video block probe and the HFI Gen1 start-up messages (malum-kext/q8b_video_*)."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent
KEXT = TESTS.parent / "malum-kext"


class TestQ8BVideo(unittest.TestCase):
    def run_driver(self, name: str, passes: int) -> None:
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            self.skipTest("no host C++ compiler")
        for opt in ("-O0", "-O2"):
            with self.subTest(opt=opt), tempfile.TemporaryDirectory() as tmp:
                exe = Path(tmp) / name
                subprocess.run([cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined", opt,
                                "-I", KEXT, TESTS / f"{name}.cpp", "-o", exe], check=True)
                r = subprocess.run([exe], capture_output=True, text=True)
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                self.assertEqual(r.stdout.count("PASS "), passes, r.stdout)

    def test_power_sequence(self) -> None:
        self.run_driver("q8b_video_driver", 6)

    def test_hfi_messages(self) -> None:
        self.run_driver("q8b_video_hfi_driver", 5)

    def test_freestanding(self) -> None:
        """The kext build is freestanding: both headers must compile without the hosted library."""
        cxx = shutil.which("clang++")
        if not cxx:
            self.skipTest("no clang++")
        for header in ("q8b_video_state.hpp", "q8b_video_hfi.hpp"):
            subprocess.run([cxx, "-std=c++20", "-ffreestanding", "-fno-exceptions", "-fno-rtti", "-Wall", "-Wextra",
                            "-Werror", "-fsyntax-only", "-I", KEXT, "-x", "c++", "-"],
                           input=f'#include "{header}"\n', text=True, check=True)

    def test_probe_is_off_by_default_and_built(self) -> None:
        source = (KEXT / "q8b_video_probe.cpp").read_text()
        self.assertIn('kpi_PE_parse_boot_argn("malum_q8b_video"', source)
        build = (KEXT / "build_malum_kext.py").read_text()
        self.assertEqual(build.count('"q8b_video_probe.cpp"'), 2)  # SOURCES_Q8B and FAR_BSS_SOURCES_Q8B
        self.assertIn("q8b_video_probe::run_if_requested(display)", (KEXT / "malum_q8b_entry.cpp").read_text())


if __name__ == "__main__":
    unittest.main()
