"""malum_ycbcr_fits (malum-metal/ycbcr_target.h): a two-plane Y'CbCr surface the kernels of mfcs_ycbcr.metal would
leave is no render target."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

METAL = Path(__file__).resolve().parent.parent / "malum-metal"
SOURCE = r"""
#include <stdio.h>
#include "ycbcr_target.h"
static int fails;
#define IS(expected, ...)                                                                  \
    do {                                                                                   \
        if (malum_ycbcr_fits(__VA_ARGS__) != (expected)) {                                 \
            printf("line %d: not %d\n", __LINE__, (expected));                             \
            fails = 1;                                                                     \
        }                                                                                  \
    } while (0)
int main(void) {
    const struct malum_ycbcr_format *v = malum_ycbcr_format('420v', 500),
                                    *x = malum_ycbcr_format('x444', 507);
    /* 64 x 32: 2048 bytes of luma, then 16 chroma rows of 64 */
    IS(1, v, 64, 32, 0, 64, 2048, 64, 32, 16, 3072);
    IS(0, v, 64, 32, 0, 64, 2048, 64, 32, 15, 3072);         /* chroma plane too low */
    IS(0, v, 64, 32, 0, 64, 2048, 64, 31, 16, 3072);         /* too narrow */
    IS(0, v, 64, 32, 0, 60, 2048, 64, 32, 16, 3072);         /* luma rows too short */
    IS(0, v, 64, 32, 0, 64, 2048, 60, 32, 16, 3072);         /* chroma rows too short */
    IS(0, v, 64, 32, 0, 66, 2112, 64, 32, 16, 4096);         /* rows that start inside a word */
    IS(0, v, 64, 32, 0, 64, 2050, 64, 32, 16, 4096);         /* a plane that does */
    IS(0, v, 64, 32, 0, 64, 2048, 64, 32, 16, 3071);         /* one byte short */
    IS(0, v, 64, 32, 0, 64, 2044, 64, 32, 16, 3072);         /* chroma over luma */
    IS(1, v, 64, 32, 1024, 64, 0, 64, 32, 16, 3072);         /* chroma first */
    IS(0, v, 64, 32, 960, 64, 0, 64, 32, 16, 4096);          /* luma over chroma */
    /* 6 x 2: the kernels take the whole words of 8 pixels in a chroma row */
    IS(1, v, 6, 2, 0, 8, 16, 8, 3, 1, 24);
    IS(0, v, 6, 2, 0, 8, 16, 4, 3, 1, 24);
    IS(0, v, 6, 2, 0, 8, 16, 8, 3, 1, 22);
    /* 10 bits, a sample per pixel: a chroma row is twice a luma row */
    IS(1, x, 64, 32, 0, 128, 4096, 256, 64, 32, 12288);
    IS(0, x, 64, 32, 0, 128, 4096, 128, 64, 32, 12288);
    /* nothing, and sizes whose products would wrap */
    IS(0, v, 0, 32, 0, 64, 2048, 64, 32, 16, 3072);
    IS(0, v, 64, 0, 0, 64, 2048, 64, 32, 16, 3072);
    IS(0, v, 64, 32, 0, UINT64_MAX & ~(uint64_t)3, 2048, 64, 32, 16, 3072);
    IS(0, v, 64, 32, 0, 64, 2048, UINT64_MAX & ~(uint64_t)3, 32, 16, 3072);
    IS(0, v, 64, 32, UINT64_MAX & ~(uint64_t)3, 64, 2048, 64, 32, 16, 3072);
    IS(0, v, 64, 32, 0, 64, UINT64_MAX & ~(uint64_t)3, 64, 32, 16, 3072);
    IS(0, v, UINT64_MAX, 32, 0, 64, 2048, 64, UINT64_MAX, 16, 3072);
    IS(0, v, 64, 32, 0, 64, 2048, 64, 32, 16, (uint64_t)1 << 32); /* past what the kernels index */
    return fails;
}
"""


class TestYCbCrTarget(unittest.TestCase):
    def test_planes_that_fit(self):
        cc = shutil.which("clang") or shutil.which("gcc")
        if not cc:
            raise unittest.SkipTest("no host C compiler")
        with tempfile.TemporaryDirectory() as tmp:
            source, exe = Path(tmp) / "fits.c", Path(tmp) / "fits"
            source.write_text(SOURCE)
            subprocess.run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-multichar",
                            "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-I", METAL, source,
                            "-o", exe], check=True)
            run = subprocess.run([exe], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
