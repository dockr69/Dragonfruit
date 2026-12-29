"""Host tests for the Q8B's HDMI replug handling (malum-kext/q8b_dp_aux.* and q8b_dp_replug.*): AUX transactions,
the retraining sequence and its failures, and the watch, against a model in tests/q8b_dp_replug.cpp."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent
KEXT = TESTS.parent / "malum-kext"


class TestQ8bDpReplug(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cxx = shutil.which("clang++")
        if not cxx:
            raise unittest.SkipTest("no host clang++")
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.exe = Path(tmp.name) / "q8b_dp_replug"
        subprocess.run([cxx, "-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                        "-fno-sanitize-recover=all", "-I", KEXT, TESTS / "q8b_dp_replug.cpp", KEXT / "q8b_dp_aux.cpp",
                        KEXT / "q8b_dp_replug.cpp", "-o", cls.exe], check=True)

    def scenario(self, name: str) -> None:
        r = subprocess.run([self.exe, name], capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        self.assertIn(f"{name} PASS", r.stdout)

    def test_aux_read_write(self) -> None:
        self.scenario("aux_read_write")

    def test_aux_failures_are_bounded(self) -> None:
        self.scenario("aux_failures_are_bounded")

    def test_retrain_sequence(self) -> None:
        self.scenario("retrain_sequence")

    def test_retrain_tps_follows_caps(self) -> None:
        self.scenario("retrain_tps_follows_caps")

    def test_retrain_failures(self) -> None:
        self.scenario("retrain_failures")

    def test_watch_takes_snapshot_and_stays_quiet(self) -> None:
        self.scenario("watch_takes_snapshot_and_stays_quiet")

    def test_watch_without_trained_link_has_no_snapshot(self) -> None:
        self.scenario("watch_without_trained_link_has_no_snapshot")

    def test_watch_mode_never_writes_the_link(self) -> None:
        self.scenario("watch_mode_never_writes_the_link")

    def test_watch_retrains_after_replug(self) -> None:
        self.scenario("watch_retrains_after_replug")

    def test_watch_retrains_on_sink_count(self) -> None:
        self.scenario("watch_retrains_on_sink_count")

    def test_watch_retrains_a_lost_link_and_gives_up(self) -> None:
        self.scenario("watch_retrains_a_lost_link_and_gives_up")


if __name__ == "__main__":
    unittest.main()
