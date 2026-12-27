#!/usr/bin/env python3
"""Host tests for the Q8B loader's DSP start guard and boot time record (malum-xlate/q8b/q8b_boot.c, the record's
fixups in q8b_layout.c and the packer). The end-to-end check, with real UEFI variables and a driver that hangs at
ExitBootServices, is part of malum-xlate/q8b/qemu_smoke.py."""
from __future__ import annotations

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from test_q8b_loader import CC, Q8B_DIR, REPO_ROOT, qb, sample_bundle
from test_q8b_stage1b import appledt, build

FRESH_ARMED = "4d4447310100" + "0000"  # magic, pending, hangs, two zero bytes


def state(pending: int, hangs: int) -> str:
    return "4d444731" + f"{pending:02x}{hangs:02x}0000"


@unittest.skipUnless(CC, "no host C compiler")
class BootTestCase(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.tmp = Path(tempfile.mkdtemp(prefix="malum-q8b-boot-"))
        cls.driver = cls.tmp / "driver"
        flags = ["-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", f"-I{Q8B_DIR}"]
        srcs = [str(REPO_ROOT / "tests/q8b_boot_driver.c"), str(Q8B_DIR / "q8b_boot.c"),
                str(Q8B_DIR / "q8b_layout.c")]
        subprocess.run([CC, *flags, "-fsanitize=address,undefined", "-fno-sanitize-recover=all", *srcs,
                        "-o", str(cls.driver)], check=True)

    @classmethod
    def tearDownClass(cls) -> None:
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def drive(self, *args: object) -> str:
        r = subprocess.run([str(self.driver), *map(str, args)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        return r.stdout.strip()


class TestDspGuard(BootTestCase):
    def plan(self, stored: str, retry: int = 0) -> str:
        return self.drive("plan", stored, retry)

    def test_fresh_start_arms_the_marker(self) -> None:
        self.assertEqual(self.plan("none"), f"start {FRESH_ARMED}")

    def test_a_start_that_did_not_come_through_skips_once(self) -> None:
        self.assertEqual(self.plan(state(1, 0)), f"skip-once {state(0, 1)}")
        self.assertEqual(self.plan(state(0, 1)), f"start {state(1, 1)}")

    def test_the_second_hang_latches_the_dsps_off(self) -> None:
        self.assertEqual(self.plan(state(1, 1)), f"latched {state(0, 2)}")
        self.assertEqual(self.plan(state(0, 2)), "latched -")

    def test_a_hanging_firmware_hangs_at_most_twice(self) -> None:
        stored, hangs = "none", 0
        for _ in range(50):
            decision, written = self.plan(stored).split()
            if written != "-":
                stored = written
            hangs += decision == "start"  # it never returns: the marker stays as armed
        self.assertEqual(hangs, 2)

    def test_retry_starts_over(self) -> None:
        for stored in (state(0, 2), state(1, 1), state(0, 255)):
            with self.subTest(stored):
                self.assertEqual(self.plan(stored, retry=1), f"start {FRESH_ARMED}")

    def test_the_counter_does_not_wrap(self) -> None:
        self.assertEqual(self.plan(state(1, 255)), f"latched {state(0, 255)}")

    def test_bytes_that_are_no_marker_count_as_none(self) -> None:
        for stored in ("00", "4d444731", state(1, 2)[:-2], state(1, 2) + "00", "ffffffffffffffff"):
            with self.subTest(stored):
                self.assertEqual(self.plan(stored), f"start {FRESH_ARMED}")

    def test_arms_only_when_the_firmware_can_clear_after_exit_boot_services(self) -> None:
        self.assertEqual(self.drive("armable", "none"), "yes")  # no table: every runtime service is offered
        self.assertEqual(self.drive("armable", "0x3fff"), "yes")
        self.assertEqual(self.drive("armable", "0x3fbf"), "no")  # bit 6: SetVariable
        self.assertEqual(self.drive("armable", "0"), "no")


class TestBootRecord(BootTestCase):
    def test_ticks_to_microseconds(self) -> None:
        self.assertEqual(self.drive("us", 19_200_000, 19_200_000), "1000000")
        self.assertEqual(self.drive("us", 28_800_000, 19_200_000), "1500000")
        self.assertEqual(self.drive("us", 2**63, 19_200_000), str(2**63 * 1_000_000 // 19_200_000))
        self.assertEqual(self.drive("us", 5, 0), "0")

    def test_guard_word(self) -> None:
        # bits 0..7 decision + 1, bit 8 armed, bit 9 cleared after ExitBootServices, bits 16..23 hangs
        self.assertEqual(int(self.drive("word", 0, 1, 1, 0)), 0x301)
        self.assertEqual(int(self.drive("word", 2, 0, 0, 2)), 0x20003)
        self.assertEqual(int(self.drive("word", 0, 1, 0, 1)), 0x10101)

    def record_fixups(self) -> list[int]:
        return [qb.FIX_BOOT_ENTRY_US, qb.FIX_BOOT_BUNDLE_US, qb.FIX_BOOT_EBS_US, qb.FIX_BOOT_DSP_US,
                qb.FIX_BOOT_JUMP_US, qb.FIX_BOOT_DSP_GUARD]

    def test_fixup_numbers(self) -> None:
        self.assertEqual(self.record_fixups(), [26, 27, 28, 29, 30, 31])

    def bundle_with(self, kind: int, width: int) -> Path:
        def dt(*_a, **_k):
            return bytes(64), [(kind, width, 16, 0)]

        p = self.tmp / "b.bin"
        p.write_bytes(sample_bundle(devicetree=dt))
        return p

    def test_the_loader_writes_a_value_into_its_cell(self) -> None:
        for kind in self.record_fixups():
            with self.subTest(kind):
                found, _, _, back = self.drive("patch", self.bundle_with(kind, 8), kind, 123456789).split()
                self.assertEqual((found, back), ("1", "123456789"))

    def test_a_bundle_without_the_cell_is_left_alone(self) -> None:
        found, *_ = self.drive("patch", self.bundle_with(qb.FIX_PHYS, 8), qb.FIX_BOOT_JUMP_US, 7).split()
        self.assertEqual(found, "0")

    def test_a_record_cell_must_be_eight_bytes(self) -> None:
        out = self.drive("patch", self.bundle_with(qb.FIX_BOOT_ENTRY_US, 4), qb.FIX_BOOT_ENTRY_US, 1)
        self.assertEqual(out, "ERR boot record fixup is not 8 bytes")


class TestBootRecordNode(unittest.TestCase):
    """make_bundle.py --boot-times: /chosen/malum-boot, one 8-byte cell per value; off by default."""

    def test_off_by_default(self) -> None:
        blob, fixups = build()
        self.assertNotIn("/device-tree/chosen/malum-boot", appledt.DeviceTree(blob).nodes)
        self.assertFalse([k for k, *_ in fixups if k >= qb.FIX_BOOT_ENTRY_US])

    def test_the_node_has_a_cell_for_every_value(self) -> None:
        blob, fixups = build(boot_times=True)
        cells = {k: (w, off) for k, w, off, _ in fixups if k >= qb.FIX_BOOT_ENTRY_US}
        self.assertEqual(sorted(cells), list(range(26, 32)))
        self.assertEqual({w for w, _ in cells.values()}, {8})
        for _, off in cells.values():
            self.assertEqual(blob[off:off + 8], bytes(8))  # zero with a loader that does not write them
        dt = appledt.DeviceTree(blob)
        for name in ("entry-us", "bundle-us", "ebs-us", "dsp-us", "jump-us", "dsp-guard"):
            self.assertEqual(len(dt.get("/device-tree/chosen/malum-boot", name)), 8)


if __name__ == "__main__":
    unittest.main()
