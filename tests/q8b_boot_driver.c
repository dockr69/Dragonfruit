/* Host driver for malum-xlate/q8b/q8b_boot.c, used by tests/test_q8b_boot.py.
 *
 *   plan HEX|none RETRY     the DSP guard's decision for the stored variable bytes: "<decision> <hex to store|->"
 *   armable ATTRS_TABLE     "yes" when the firmware offers SetVariable after ExitBootServices ("none": no table)
 *   us TICKS FREQ           counter ticks in microseconds
 *   word PLAN ARMED CLEARED HANGS   the dsp-guard word of the boot record
 *   patch FILE KIND VALUE   validate, copy the segments, apply the fixups, mq8b_patch_u64; prints
 *                           "<found> <segment> <offset> <8 bytes read back>"
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "q8b_boot.h"
#include "q8b_layout.h"

static unsigned long long num(const char *s) {
    return strtoull(s, NULL, 0);
}

static const char *const kNames[] = {"start", "skip-once", "latched"};

static int plan(const char *hex, const char *retry) {
    uint8_t data[32];
    uint64_t size = 0;
    if (strcmp(hex, "none"))
        for (; hex[2 * size] && size < sizeof(data); ++size) {
            const char byte[3] = {hex[2 * size], hex[2 * size + 1], 0};
            data[size] = (uint8_t)strtoul(byte, NULL, 16);
        }
    const struct mq8b_dsp_plan p = mq8b_dsp_guard_plan(size ? data : NULL, size, atoi(retry));
    printf("%s ", kNames[p.decision]);
    if (!p.write) printf("-");
    for (unsigned i = 0; p.write && i < sizeof(p.next); ++i) printf("%02x", ((const uint8_t *)&p.next)[i]);
    printf("\n");
    return 0;
}

static int patch(const char *path, uint32_t kind, uint64_t value) {
    static uint8_t bundle[1 << 20], copy[MQ8B_MAX_SEGMENTS][1 << 16];
    FILE *f = fopen(path, "rb");
    if (!f) return 1;
    const uint64_t size = fread(bundle, 1, sizeof(bundle), f);
    fclose(f);
    const char *err = mq8b_validate(bundle, size);
    if (err) return printf("ERR %s\n", err), 0;
    const struct mq8b_bundle_header h = mq8b_header(bundle);
    uint8_t *dest[MQ8B_MAX_SEGMENTS];
    for (uint32_t i = 0; i < h.segment_count; ++i) {
        const struct mq8b_segment s = mq8b_segment_at(bundle, i);
        if (s.mem_size > sizeof(copy[i])) continue; /* the test bundle's large segments carry no fixup read here */
        memcpy(copy[i], bundle + s.file_offset, s.file_size);
        dest[i] = copy[i];
    }
    const int found = mq8b_patch_u64(bundle, dest, kind, value);
    uint32_t seg = 0;
    uint64_t off = 0, back = 0;
    if (mq8b_fixup_find(bundle, kind, &seg, &off)) memcpy(&back, copy[seg] + off, 8);
    printf("%d %u %llu %llu\n", found, seg, (unsigned long long)off, (unsigned long long)back);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 4 && !strcmp(argv[1], "plan")) return plan(argv[2], argv[3]);
    if (argc == 3 && !strcmp(argv[1], "armable")) {
        const uint32_t supported = strcmp(argv[2], "none") ? (uint32_t)num(argv[2]) : 0;
        puts(mq8b_runtime_set_variable(strcmp(argv[2], "none") ? &supported : NULL) ? "yes" : "no");
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "us"))
        return printf("%llu\n", (unsigned long long)mq8b_ticks_us(num(argv[2]), num(argv[3]))), 0;
    if (argc == 6 && !strcmp(argv[1], "word"))
        return printf("%llu\n", (unsigned long long)mq8b_dsp_guard_word((uint32_t)num(argv[2]), atoi(argv[3]),
                                                                        atoi(argv[4]), (uint32_t)num(argv[5]))),
               0;
    if (argc == 5 && !strcmp(argv[1], "patch")) return patch(argv[2], (uint32_t)num(argv[3]), num(argv[4]));
    fprintf(stderr, "usage\n");
    return 2;
}
