/* Host scenarios for malum-kext/q8b_fan_svc against a scripted service. */
#include "q8b_fan_svc.hpp"

#include <cstdio>
#include <cstring>
#include <vector>

using namespace malum::q8b_fan_svc;

static int failed;
static void expect(bool ok, const char *what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    failed += !ok;
}

using Words = std::vector<uint32_t>;
constexpr uint32_t kAll = 1u << 1 | 1u << 5 | 1u << 6;
constexpr uint64_t kS = 1000000000ull;

struct Service {
    Client c;
    std::vector<Words> asked;
    bool busy = false;
    uint32_t caps = kAll, mode = 2, refuse = 0;
    Words state{0, 1, 0, 1, 0, 415, 1, 0, 398, 27563, 27563, 3, 39375, 99, 0, 0, 2, 0};

    Service(Profile want) {
        c.ctx = this;
        c.want = want;
        c.send = [](void *ctx, const uint8_t *d, uint32_t n) {
            auto *s = static_cast<Service *>(ctx);
            if (s->busy) return -1;
            Words w(n / 4);
            std::memcpy(w.data(), d, n);
            s->asked.push_back(w);
            return 0;
        };
        channel_state(c, true);
    }
    void say(const Words &w, uint32_t cut = 0) {
        receive(c, reinterpret_cast<const uint8_t *>(w.data()), static_cast<uint32_t>(w.size() * 4 - cut));
    }
    Words answer(const Words &payload, uint32_t status = 0) const {
        const Words &q = asked.back();
        Words w{0x58444152, 1 | 24 << 16, q[2], q[3], status, static_cast<uint32_t>(payload.size() * 4)};
        w.insert(w.end(), payload.begin(), payload.end());
        return w;
    }
    /* One step and the service's answer to it. */
    void round(uint64_t now) {
        const size_t n = asked.size();
        step(c, now);
        if (asked.size() == n) return;
        const uint32_t op = asked.back()[2];
        if (op == refuse) return say(answer({}, 0xffffffea));
        say(answer(op == 0x02 ? Words{1, caps} : op == 0x50 ? state : op == 0x52 ? Words{mode, 200} : Words{}));
    }
    Words ops() const {
        Words o;
        for (const Words &w : asked) o.push_back(w[2]);
        return o;
    }
};

int main() {
    {
        Service s(Profile::Keep);
        s.round(1);
        expect(s.asked[0] == Words{0x58444152, 1 | 24 << 16, 0x02, 1, 0, 0}, "the first question is the version");
        for (uint64_t t = 1; t <= 11; ++t) s.round(t * kS);
        expect(s.ops() == Words{0x02, 0x50, 0x50, 0x50}, "then the state every five seconds, and no change");
        expect(s.c.percent == 30 && s.c.cpu_deci == 415 && s.c.gpu_deci == 398 && s.c.states == 3,
               "speed and temperatures are read");
        s.state[3] = 0;
        s.state[5] = ~0u;
        s.state[9] = 40000;
        s.round(20 * kS);
        expect(s.c.percent == ~0u && s.c.cpu_deci == 0, "values that are not valid are not taken");
    }
    {
        Service s(Profile::Quiet);
        for (int i = 0; i < 6; ++i) s.round(1);
        expect(s.ops() == Words{0x02, 0x10, 0x52, 0x50} && s.asked[1].size() == 7 && s.asked[1][6] == 0,
               "the quiet curve is chosen once");
        Service full(Profile::Performance);
        full.mode = 0;
        for (int i = 0; i < 6; ++i) full.round(1);
        expect(full.ops() == Words{0x02, 0x10, 0x52, 0x51, 0x50} && full.asked[1][6] == 1 &&
                   full.asked[3] == Words{0x58444152, 1 | 24 << 16, 0x51, 4, 0, 8, 2, 200},
               "a fan held at a speed goes back to its curve");
        Service no(Profile::Quiet);
        no.refuse = 0x10;
        for (uint64_t t = 1; t <= 20; ++t) no.round(t * kS);
        expect(no.c.last_status == -22 && no.c.percent == 30 && no.ops()[1] == 0x10 && no.ops()[2] == 0x50 &&
                   no.ops().back() == 0x50, "a refused change is not repeated, reading goes on");
        Service old(Profile::Quiet);
        old.caps = 1u << 5;
        for (int i = 0; i < 6; ++i) old.round(1);
        expect(old.ops() == Words{0x02, 0x50}, "a service without profiles is only read");
    }
    {
        Service s(Profile::Quiet);
        s.caps = 0;
        for (uint64_t t = 1; t <= 60; ++t) s.round(t * kS);
        expect(s.c.gave_up && s.asked.size() == 1, "one without a fan is left alone");
        Service quiet(Profile::Quiet);
        for (uint64_t t = 1; t <= 60; ++t) step(quiet.c, t * kS);
        expect(quiet.c.gave_up && quiet.asked.size() == kMaxFailures, "and one that does not answer");
        channel_state(quiet.c, false);
        step(quiet.c, 99 * kS);
        expect(quiet.asked.size() == kMaxFailures, "nothing is sent on a closed channel");
        channel_state(quiet.c, true);
        quiet.round(100 * kS);
        expect(quiet.asked.size() == kMaxFailures + 1 && !quiet.c.gave_up, "a new one starts again");
    }
    {
        Service s(Profile::Keep);
        s.busy = true;
        step(s.c, 1);
        s.busy = false;
        expect(!s.c.waiting && s.c.seq == 0, "a full link is tried again");
        step(s.c, 2);
        const Words good = s.answer({1, kAll});
        Words w = good;
        s.say(w, 5);
        w[0] ^= 1; s.say(w); w = good;
        w[1] = 2 | 24 << 16; s.say(w); w = good;
        w[1] = 1 | 20 << 16; s.say(w); w = good;
        w[1] = 1 | 0xffffu << 16; s.say(w); w = good;
        w[3] = 77; s.say(w); w = good;
        w[5] = 0xfffffff0; s.say(w);
        s.say({});
        expect(s.c.waiting && s.c.failures == 0, "malformed and foreign messages are ignored");
        s.say(good);
        expect(!s.c.waiting && s.c.caps == kAll, "the answer still counts");
        s.say(good);
        step(s.c, 3);
        s.say(s.answer(Words(15, 1)));
        expect(s.c.states == 0 && s.c.failures == 1, "a state that is too short is none");
    }
    std::puts(failed ? "q8b_fan_svc FAIL" : "q8b_fan_svc PASS");
    return failed != 0;
}
