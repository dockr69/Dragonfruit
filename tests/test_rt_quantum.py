"""The kernel's upper limit for real-time threads: its one reader found in the kernelcache and the code that computes it
changed for CoreAudio on the Q8B (malum-kext/kpi_rt_quantum.py). MALUM_KC_REF names a real kernelcache for the tests
of the real kernel; MALUM_KC_IN the translated one, by default vma2_arm64_e.img next to it."""
import os
import platform
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent
KEXT = TESTS.parent / "malum-kext"
sys.path.insert(0, str(KEXT))
import kpi_rt_quantum  # noqa: E402

BASE = 0xFFFFFE0007004000
FUNC = BASE + 0x1000
LIMIT = BASE + 0x5B70
WRITE = BASE + 0x2000
REAL_LIMIT = 0xFFFFFE000ABB6B70
REAL_SHIFT = 0xFFFFFE0009F659B8  # the one instruction the patch changes in 27.2.1


def adrp(rd: int, at: int, to: int) -> int:
    d = ((to >> 12) - (at >> 12)) & 0x1FFFFF
    return 0x90000000 | (d & 3) << 29 | (d >> 2) << 5 | rd


def ldr_w(rt: int, rn: int, to: int) -> int:
    return 0xB9400000 | ((to & 0xFFF) >> 2) << 10 | rn << 5 | rt


def str_w(rt: int, rn: int, to: int) -> int:
    return 0xB9000000 | ((to & 0xFFF) >> 2) << 10 | rn << 5 | rt


def check_code(at: int, high: int, low: int) -> list[int]:
    """As in macOS 27.2.1: constraint >= computation, computation <= high, computation >= low."""
    return [adrp(10, at, high), ldr_w(10, 10, high), adrp(11, at + 8, low), ldr_w(11, 11, low),
            0x6B08013F,   # cmp w9, w8
            0x7A4A2102,   # ccmp w8, w10, #2, hs
            0x7A4B9100]   # ccmp w8, w11, #0, ls


def write_code(at: int, to: int) -> list[int]:
    """As sched_timebase_init in macOS 27.2.1, w8 the timer's rate: max_rt_quantum = w8 / 20."""
    return [0x529999A9, 0x72B99989,  # mov w9, #0xcccccccd
            0x9BA97D09,              # umull x9, w8, w9
            0xD364FD29,              # lsr x9, x9, #36
            adrp(10, at + 16, to), str_w(9, 10, to)]


def image(*places: tuple[int, int, int], writes: tuple[tuple[int, int], ...] = ()) -> bytearray:
    raw = bytearray(0x8000)
    for at, high, low in places:
        struct.pack_into("<7I", raw, at - BASE, *check_code(at, high, low))
    for at, to in writes:
        struct.pack_into("<6I", raw, at - BASE, *write_code(at, to))
    return raw


class TestFind(unittest.TestCase):
    syms = {"_thread_policy_set": FUNC}

    def find(self, raw: bytes) -> int:
        return kpi_rt_quantum.find_max_rt_quantum(raw, self.syms, BASE)

    def test_finds_the_upper_limit(self) -> None:
        self.assertEqual(self.find(image((FUNC + 0x43C, LIMIT, LIMIT + 4))), LIMIT)

    def test_nothing_or_two_answers_are_refused(self) -> None:
        for raw in (image(), image((FUNC + 0x100, LIMIT, LIMIT + 4), (FUNC + 0x200, LIMIT + 16, LIMIT + 20)),
                    image((FUNC + 0x100, LIMIT, LIMIT + 8))):
            with self.assertRaises(RuntimeError):
                self.find(raw)

    @unittest.skipUnless(os.environ.get("MALUM_KC_REF"), "MALUM_KC_REF names no kernelcache")
    def test_real_kernel(self) -> None:
        import gen_vma2_kpi
        kc = Path(os.environ["MALUM_KC_REF"])
        syms, _ = gen_vma2_kpi.load_symbols(kc)
        self.assertEqual(kpi_rt_quantum.find_max_rt_quantum(kc.read_bytes(), syms, gen_vma2_kpi.VIRT_BASE), REAL_LIMIT)


class TestPatch(unittest.TestCase):
    def patch(self, raw: bytearray) -> int:
        return kpi_rt_quantum.raise_max_rt_quantum(raw, LIMIT, BASE)

    def test_changes_only_the_shift(self) -> None:
        raw = image(writes=((WRITE, LIMIT),))
        before = bytes(raw)
        self.assertEqual(self.patch(raw), WRITE + 12)
        changed = [i for i in range(0, len(raw), 4) if raw[i:i + 4] != before[i:i + 4]]
        self.assertEqual(changed, [WRITE + 12 - BASE])
        self.assertEqual(struct.unpack_from("<I", raw, changed[0])[0], 0x53047D09)  # lsr w9, w8, #4

    def test_a_second_build_changes_nothing(self) -> None:
        raw = image(writes=((WRITE, LIMIT),))
        self.patch(raw)
        once = bytes(raw)
        self.assertEqual(self.patch(raw), WRITE + 12)
        self.assertEqual(bytes(raw), once)

    def test_other_kernels_are_refused_unchanged(self) -> None:
        other_divisor = image(writes=((WRITE, LIMIT),))
        struct.pack_into("<I", other_divisor, WRITE + 12 - BASE, 0xD365FD29)
        for raw in (image(), image(writes=((WRITE, LIMIT + 4),)), other_divisor,
                    image(writes=((WRITE, LIMIT), (WRITE + 0x100, LIMIT)))):
            before = bytes(raw)
            with self.assertRaises(RuntimeError):
                self.patch(raw)
            self.assertEqual(bytes(raw), before)

    @unittest.skipUnless(platform.system() == "Darwin" and platform.machine() == "arm64", "runs AArch64 code")
    def test_what_the_instructions_compute(self) -> None:
        """Runs the kernel's words and the patched ones: the Q8B's 19.2 MHz give 960,000 and 1,200,000 ticks."""
        stock = write_code(WRITE, LIMIT)[:4]
        patched = image(writes=((WRITE, LIMIT),))
        self.patch(patched)
        patched = list(struct.unpack_from("<4I", patched, WRITE - BASE))

        def function(name: str, words: list[int]) -> str:
            code = "".join(f".inst {w:#010x}\\n" for w in words)
            return (f"static uint32_t {name}(uint32_t hz) {{ register uint32_t w8 __asm__(\"w8\") = hz; "
                    f"register uint64_t x9 __asm__(\"x9\"); __asm__ volatile(\"{code}\" : \"=r\"(x9) : \"r\"(w8)); "
                    "return (uint32_t)x9; }\n")

        with tempfile.TemporaryDirectory() as td:
            src, exe = Path(td) / "t.c", Path(td) / "t"
            src.write_text("#include <stdint.h>\n#include <stdio.h>\n" + function("stock", stock) +
                           function("patched", patched) +
                           'int main(void) { printf("%u %u\\n", stock(19200000u), patched(19200000u)); }\n')
            subprocess.run(["/usr/bin/clang", "-Wall", "-Wextra", "-Werror", src, "-o", exe], check=True)
            self.assertEqual(subprocess.check_output([exe], text=True), "960000 1200000\n")


@unittest.skipUnless(os.environ.get("MALUM_KC_REF"), "MALUM_KC_REF names no kernelcache")
class TestBuild(unittest.TestCase):
    """The build scripts on the real kernel; needs the LLVM tools on PATH."""

    def shift_word(self, target: str) -> int:
        ref = Path(os.environ["MALUM_KC_REF"])
        kc_in = Path(os.environ.get("MALUM_KC_IN", ref.with_name("vma2_arm64_e.img")))
        with tempfile.TemporaryDirectory() as td:
            out = Path(td) / "out.img"
            subprocess.run([sys.executable, KEXT / "build_malum_kext.py", "--target", target, "--kc-ref", ref,
                            "--kc-in", kc_in, "--kc-out", out, "--build-dir", Path(td) / "build"],
                           check=True, capture_output=True)
            return struct.unpack_from("<I", out.read_bytes(), REAL_SHIFT - BASE)[0]

    def test_q8b_kernel_computes_the_higher_limit(self) -> None:
        self.assertEqual(self.shift_word("q8b"), 0x53047D09)

    def test_pi5_kernel_is_not_touched(self) -> None:
        self.assertEqual(self.shift_word("pi5"), 0xD364FD29)


if __name__ == "__main__":
    unittest.main()
