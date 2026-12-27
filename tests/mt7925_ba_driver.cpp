/* Host test for the receive reorder buffer of the MT7925 driver (malum-kext/mt7925_ba.cpp) and for the block-ack
 * management frames. */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#include "../malum-kext/mt7925_ba.hpp"
#include "../malum-kext/wlan_frames.hpp"

#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            std::fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #x);                              \
            std::exit(1);                                                                                    \
        }                                                                                                    \
    } while (0)

using namespace malum;
using namespace malum::mt7925;

namespace {

std::vector<unsigned> g_out;

void sink(void *, const RxFrame &rx) {
    CHECK(rx.len == 20 && rx.data[1] == rx.data[19]);
    g_out.push_back(rx.data[0] | rx.data[1] << 8);
}

/* A frame whose bytes name its sequence number; the buffer is gone after the call, as a card's is. */
void push(Reorder &r, unsigned sn) {
    std::vector<uint8_t> data(20, static_cast<uint8_t>(sn >> 8));
    data[0] = static_cast<uint8_t>(sn);
    RxFrame rx{};
    rx.data = data.data();
    rx.len = 20;
    reorder_push(r, static_cast<uint16_t>(sn), rx, sink, nullptr);
}

std::vector<unsigned> took() {
    std::vector<unsigned> v;
    v.swap(g_out);
    return v;
}

using V = std::vector<unsigned>;

void order() {
    auto r = std::make_unique<Reorder>();
    reorder_start(*r, 10);
    push(*r, 10);
    CHECK(took() == V({10}));
    push(*r, 12), push(*r, 13);
    CHECK(took().empty());
    push(*r, 12); /* again */
    push(*r, 11);
    CHECK(took() == V({11, 12, 13}));
    push(*r, 11); /* behind the window */
    CHECK(took().empty());
}

void window() {
    auto r = std::make_unique<Reorder>();
    reorder_start(*r, 4090); /* the numbers wrap at 4096 */
    push(*r, 4092), push(*r, 2);
    CHECK(took().empty());
    push(*r, 10); /* past the window, which now starts at 4091: that one is still waited for */
    CHECK(took().empty());
    push(*r, 30); /* far past it: everything held, in order */
    CHECK(took() == V({4092, 2, 10}));
    for (unsigned sn = 15; sn < 30; ++sn)
        push(*r, sn);
    const V got = took();
    CHECK(got.size() == 16 && got.front() == 15 && got.back() == 30);
}

void timeout() {
    auto r = std::make_unique<Reorder>();
    reorder_start(*r, 0);
    push(*r, 2), push(*r, 5);
    reorder_age(*r, kReorderWaitMs - 1, sink, nullptr);
    CHECK(took().empty());
    reorder_age(*r, 1, sink, nullptr); /* the hole is given up */
    CHECK(took() == V({2}));
    reorder_age(*r, kReorderWaitMs, sink, nullptr);
    CHECK(took() == V({5}));
    push(*r, 6);
    CHECK(took() == V({6}));
    push(*r, 8);
    reorder_stop(*r, sink, nullptr);
    CHECK(took() == V({8}) && !r->active);
}

void frames() {
    const uint8_t own[6] = {2, 0, 0, 0, 0, 1}, ap[6] = {2, 0, 0, 0, 0, 2};
    std::vector<uint8_t> f(24, 0);
    f[0] = 0xd0;
    std::memcpy(&f[4], own, 6);
    std::memcpy(&f[10], ap, 6);
    std::memcpy(&f[16], ap, 6);
    /* ADDBA request: dialog 7, immediate, A-MSDU, TID 0, 64 buffers, start 0x123 */
    const std::vector<uint8_t> body = {3, 0, 7, 0x03, 0x10, 0, 0, 0x30, 0x12};
    std::vector<uint8_t> a = f;
    a.insert(a.end(), body.begin(), body.end());
    const wlan::MgmtInfo m = wlan::parse_mgmt(a.data(), a.size(), own, ap);
    CHECK(m.kind == wlan::Mgmt::kAddba && m.dialog == 7 && m.tid == 0 && m.size == 64 && m.ssn == 0x123);
    for (size_t n = 0; n < a.size(); ++n) { /* cut short: nothing */
        const std::vector<uint8_t> part(a.begin(), a.begin() + n);
        CHECK(wlan::parse_mgmt(part.data(), n, own, ap).kind == wlan::Mgmt::kNone);
    }
    /* management frames may carry an HT control field (the order bit): the body starts four bytes later */
    std::vector<uint8_t> h = f;
    h[1] |= 0x80;
    h.insert(h.end(), {0x11, 0x22, 0x33, 0x44});
    h.insert(h.end(), body.begin(), body.end());
    const wlan::MgmtInfo y = wlan::parse_mgmt(h.data(), h.size(), own, ap);
    CHECK(y.kind == wlan::Mgmt::kAddba && y.dialog == 7 && y.ssn == 0x123);
    for (size_t n = 0; n < h.size(); ++n) {
        const std::vector<uint8_t> part(h.begin(), h.begin() + n);
        CHECK(wlan::parse_mgmt(part.data(), n, own, ap).kind == wlan::Mgmt::kNone);
    }
    std::vector<uint8_t> d = f;
    d.insert(d.end(), {3, 2, 0x00, 0x50, 39, 0}); /* DELBA, TID 5 */
    const wlan::MgmtInfo x = wlan::parse_mgmt(d.data(), d.size(), own, ap);
    CHECK(x.kind == wlan::Mgmt::kDelba && x.tid == 5);
    uint8_t out[wlan::kMgmtMax];
    const uint32_t n = wlan::build_addba_response(out, own, ap, 7, 0, 0, 16);
    CHECK(n == 33 && out[0] == 0xd0 && out[24] == 3 && out[25] == 1 && out[26] == 7 && !out[27] && !out[28]);
    CHECK((out[29] | out[30] << 8) == (2 | 16 << 6) && !out[31] && !out[32]);
}

/* What the worker reports: frames that had to wait, repetitions, numbers given up. */
void counters() {
    auto r = std::make_unique<Reorder>();
    reorder_start(*r, 0);
    push(*r, 0), push(*r, 2), push(*r, 2), push(*r, 1), push(*r, 0);
    CHECK(r->reordered == 1 && r->stale == 2 && !r->missed);
    push(*r, 5); /* 3 and 4 never come */
    reorder_age(*r, kReorderWaitMs, sink, nullptr);
    CHECK(r->reordered == 2 && r->missed == 2);
    push(*r, 100); /* a jump: 6 to 84 are given up at once */
    CHECK(r->missed == 2 + 79);
    reorder_start(*r, 200); /* a new session counts on */
    CHECK(r->reordered == 3 && r->stale == 2 && r->missed == 81);
    took();
}

} // namespace

int main() {
    counters();
    order();
    window();
    timeout();
    frames();
    std::puts("mt7925 ba: OK");
    return 0;
}
