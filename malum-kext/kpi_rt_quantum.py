"""XNU's max_rt_quantum, the longest computation thread_policy_set accepts for a real-time thread, raised from 50 to
62.5 ms for the Q8B. CoreAudio asks for up to 1,200,000 timer ticks: 50 ms at the 24 MHz of Apple's machines, 62.5 ms
at the SC8280XP's 19.2 MHz, so no sound starts with a buffer above 50 ms.

sched_timebase_init stores timer_hz / 20 there, and it runs again each time a CPU comes up (processor_cpu_reinit ->
clock_init -> rtclock_init), also from offline. A value written once at run time is lost then, so the computation in
the kernel is changed: timer_hz / 16.

The variable has no symbol. The check behind THREAD_TIME_CONSTRAINT_POLICY loads it and min_rt_quantum, the word after it:

    ADRP Xh; LDR Wh, [Xh, #max]; ADRP Xl; LDR Wl, [Xl, #max + 4]; CMP Wc, Wn; CCMP Wn, Wh, ...; CCMP Wn, Wl, ...
"""
from __future__ import annotations

import struct

# sched_timebase_init, the timer's rate in w8: mov w9, #0xcccccccd; umull x9, w8, w9; then the shift and the store
_COMPUTE = struct.pack("<3I", 0x529999A9, 0x72B99989, 0x9BA97D09)
_BY_20 = 0xD364FD29  # lsr x9, x9, #36
_BY_16 = 0x53047D09  # lsr w9, w8, #4
SCAN_BYTES = 0x2000  # the check is inlined 0x440 bytes behind _thread_policy_set in 27.2.1


def _global_word(adrp: int, ldr: int, at: int) -> int | None:
    """The address an ADRP/LDR W pair at `at` loads from; the W register replaces the page."""
    reg = adrp & 0x1F
    if adrp & 0x9F000000 != 0x90000000 or ldr & 0xFFC00000 != 0xB9400000 or ldr & 0x3FF != reg << 5 | reg:
        return None
    pages = (adrp >> 5 & 0x7FFFF) << 2 | adrp >> 29 & 3
    pages -= pages >> 20 << 21
    return (at & ~0xFFF) + (pages << 12) + ((ldr >> 10 & 0xFFF) << 2)


def find_max_rt_quantum(raw: bytes, syms: dict[str, int], virt_base: int) -> int:
    func = syms["_thread_policy_set"]
    code = struct.unpack_from(f"<{SCAN_BYTES // 4}I", raw, func - virt_base)
    found = set()
    for i in range(len(code) - 6):
        a, b, c, d, cmp, first, second = code[i:i + 7]
        at = func + 4 * i
        high, low = _global_word(a, b, at), _global_word(c, d, at + 8)
        if high is None or low != high + 4 or cmp & 0xFFE0FC1F != 0x6B00001F:
            continue
        value = cmp >> 16 & 0x1F  # the computation, compared with the constraint here
        if all(w & 0xFFFF0C10 == 0x7A400000 | (reg & 0x1F) << 16 and w >> 5 & 0x1F == value
               for w, reg in ((first, a), (second, c))):
            found.add(high)
    if len(found) != 1:
        raise RuntimeError(f"expected one real-time limit check in thread_policy_set, found {sorted(map(hex, found))}")
    return found.pop()


def raise_max_rt_quantum(kc: bytearray, limit_va: int, virt_base: int) -> int:
    """Makes the one computation stored at limit_va give timer_hz / 16 and returns the changed instruction's address.
    A kernel already changed stays as it is; any other code is refused and kc is not touched."""
    sites = []
    pos = kc.find(_COMPUTE)
    while pos >= 0:
        if pos % 4 == 0 and pos + 24 <= len(kc):
            shift, adrp, store = struct.unpack_from("<3I", kc, pos + 12)
            if shift in (_BY_20, _BY_16) and adrp & 0x9F00001F == 0x9000000A and store & 0xFFC003FF == 0xB9000149:
                pages = (adrp >> 5 & 0x7FFFF) << 2 | adrp >> 29 & 3
                pages -= pages >> 20 << 21
                target = (virt_base + pos + 16 & ~0xFFF) + (pages << 12) + ((store >> 10 & 0xFFF) << 2)
                if target == limit_va:
                    sites.append(pos + 12)
        pos = kc.find(_COMPUTE, pos + 1)
    if len(sites) != 1:
        raise RuntimeError(f"expected one computation of max_rt_quantum at {limit_va:#x}, found "
                           f"{[hex(virt_base + s) for s in sites]}")
    struct.pack_into("<I", kc, sites[0], _BY_16)
    return virt_base + sites[0]
