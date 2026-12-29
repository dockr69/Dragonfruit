#include "iomfb_pace.hpp"

#include <cstdio>
#include <initializer_list>

using namespace malum::display::iomfb;

static int failed;
static void expect(bool ok, const char *what) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    failed += !ok;
}

struct FakeOs {
    int held = 0, sleeps = 0, wakes = 0;
    uint64_t now = 1000, waited_to = 0;
    bool waited_locked = false;
    SwapTimer<FakeOs> *timer = nullptr;
    int swap_that_comes = 0;
    void lock() noexcept { ++held; }
    void unlock() noexcept { --held; }
    void sleep(const void *) noexcept { /* the gate's side arms while the thread sleeps */
        ++sleeps;
        --held;
        if (sleeps == 2) timer->arm(&swap_that_comes, 5000); /* the first wake-up is a stray one */
        ++held;
    }
    void wake(const void *) noexcept { ++wakes; }
    void wait_until(uint64_t us) noexcept {
        waited_locked |= held != 0;
        waited_to = us;
        now = us;
    }
};

int main() {
    expect(next_tick(0, 16667, 50) == 0, "the first swap is shown at once");
    expect(next_tick(1000, 16667, 5000) == 17667, "an early swap waits for the tick");
    expect(next_tick(1000, 16667, 17667) == 0 && next_tick(1000, 16667, 90000) == 0, "a late one does not");

    /* a picture a tick and a cursor movement in between, as WindowServer sends them while the mouse moves a window */
    expect(takes_tick(1) && takes_tick(3) && takes_tick(0), "a picture takes a tick, with or without the cursor");
    expect(!takes_tick(2), "the cursor alone does not");
    uint64_t last = 1000;
    unsigned pictures = 0;
    for (uint64_t now = 1000; now < 1000 + 60 * 16667ull;) {
        for (const uint8_t updates : {uint8_t{2}, uint8_t{1}}) {
            const uint64_t at = takes_tick(updates) ? next_tick(last, 16667, now) : 0;
            if (at) last = now = at;
            pictures += updates & 1;
        }
    }
    expect(pictures == 60, "a moving cursor leaves the pictures every tick");

    /* 2200 pixels a line, 1125 lines, the picture in lines 41 to 1120: CEA 1080p */
    Raster r;
    expect(raster_of(2200u << 16 | 44u, 2200u * 1125u, 2200u * 1121u - 1u, r) && r.lines == 1125 && r.blank_at == 1121,
           "the scan is read from the registers");
    Raster bad;
    expect(!raster_of(0, 100, 50, bad) && !raster_of(2200u << 16, 2200u * 1125u, 2200u * 1125u, bad) &&
               !raster_of(2200u << 16, 2200u * 20u, 2200u * 10u, bad) && !raster_of(~0u, ~0u, ~0u, bad),
           "a block that is off has none");
    const Raster even{1000, 900};
    expect(blank_for(1500, 1000, 400, even, 1000) == 1500 && blank_for(1200, 1000, 400, even, 1000) == 1500,
           "a tick moves to the next blank");
    expect(blank_for(2490, 1000, 400, even, 1000) == 2500 && blank_for(2600, 1000, 400, even, 1000) == 2500 &&
               blank_for(2700, 1000, 400, even, 1000) == 3500, "a later one, too; just after a blank is that blank");
    expect(blank_for(1010, 1000, 901, even, 1000) == 1010, "also when it is the last one");
    expect(blank_for(1500, 1000, 1000, even, 1000) == 1500, "a line that cannot be leaves the clock's tick");
    /* a display at 59.94 Hz under a clock of 60: a picture in every scan, all at the blank, none left out */
    uint64_t at = 777, off = 0;
    unsigned uneven = 0;
    for (unsigned i = 0; i < 5000; i++) {
        const uint64_t now = at + 3000 + i % 7 * 1000, scan = 16683;
        const uint64_t due = blank_for(at + 16667, now, static_cast<uint32_t>(now % scan * 1125 / scan), r, 16667);
        const uint64_t line = due % scan * 1125 / scan;
        off = line > 1121 ? line - 1121 : 1121 - line;
        uneven += i > 0 && (off > 3 || due - at < 16500 || due - at > 16900);
        at = due;
    }
    expect(!uneven, "ticks stay with the display for 5000 pictures");

    Intervals n;
    for (const uint64_t shown : {1000u, 17667u, 34000u, 67400u, 117400u, 200000u, 900000u, 916667u})
        n.shown(shown, 16667);
    expect(n.after[0] == 3 && n.after[1] == 1 && n.after[2] == 1 && n.after[3] == 1, "intervals, without the pause");

    SwapTimer<FakeOs> t;
    t.os.timer = &t;
    expect(t.next() == &t.os.swap_that_comes && t.os.sleeps == 2, "the thread sleeps until a swap is there");
    expect(t.os.waited_to == 5000 && !t.os.waited_locked && !t.os.held, "and waits for its tick without the lock");
    int second = 0;
    t.arm(&second, 7000);
    expect(t.next() == &second && t.os.sleeps == 2 && t.os.waited_to == 7000, "one that is there is taken at once");
    expect(!t.swap, "and only once");
    return failed != 0;
}
