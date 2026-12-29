/* Client of the ADSP firmware's fan service (q8b_fan_svc.hpp). */
#include "q8b_fan_svc.hpp"

namespace malum::q8b_fan_svc {

namespace {

constexpr uint32_t kMagic = 0x58444152; /* "RADX" */
constexpr uint32_t kVersion = 1;
constexpr uint32_t kCapProfile = 1u << 1, kCapFan = 1u << 5, kCapFanControl = 1u << 6;
constexpr uint32_t kControlAuto = 2, kMaxPwm = 255;
/* words of the GetState answer */
enum : uint32_t { kProfile = 0, kEmergency = 2, kCpuValid = 3, kCpuDeci = 5, kGpuValid = 6, kGpuDeci = 8, kDuty = 9,
                  kPeriod = 12, kStateWords = 16 };

uint32_t get(const uint8_t *p, uint32_t word = 0) noexcept {
    p += 4u * word;
    return p[0] | uint32_t{p[1]} << 8 | uint32_t{p[2]} << 16 | uint32_t{p[3]} << 24;
}
void put(uint8_t *p, uint32_t word, uint32_t v) noexcept {
    for (uint32_t i = 0; i < 4; ++i)
        p[4 * word + i] = static_cast<uint8_t>(v >> (8 * i));
}

/* The fan's duty is what the PWM leaves (Q20 inverts, q8b_fan.hpp). */
uint32_t percent_of(uint32_t duty_ns, uint32_t period_ns) noexcept {
    if (period_ns == 0 || duty_ns > period_ns) return ~0u;
    return static_cast<uint32_t>((uint64_t{period_ns - duty_ns} * 100 + period_ns / 2) / period_ns);
}

void failed(Client &c) noexcept {
    c.waiting = false;
    c.percent = ~0u;
    if (++c.failures >= kMaxFailures) c.gave_up = true;
    c.due_ns = c.sent_ns + kEveryNs;
    if (c.op != Op::GetVersion) c.op = Op::GetState; /* a refused change is not tried again */
}

/* The answer is sound: what comes next. False: it makes no sense. */
bool answered(Client &c, const uint8_t *p, uint32_t words) noexcept {
    switch (c.op) {
    case Op::GetVersion: {
        if (words < 2 || (get(p) & 0xffff) != kVersion || !(get(p, 1) & kCapFan)) {
            c.gave_up = true;
            return false;
        }
        c.caps = get(p, 1);
        const uint32_t needed = kCapProfile | kCapFanControl;
        c.op = c.want != Profile::Keep && (c.caps & needed) == needed ? Op::SetProfile : Op::GetState;
        return true;
    }
    case Op::SetProfile: c.op = Op::GetControl; return true;
    case Op::GetControl:
        if (words < 2 || get(p) > kControlAuto || get(p, 1) > kMaxPwm) return false;
        c.manual_pwm = get(p, 1);
        c.op = get(p) == kControlAuto ? Op::GetState : Op::SetControl;
        return true;
    case Op::SetControl: c.op = Op::GetState; return true;
    case Op::GetState:
        if (words < kStateWords) return false;
        c.profile = get(p, kProfile);
        c.emergency = get(p, kEmergency);
        c.cpu_deci = get(p, kCpuValid) ? static_cast<int32_t>(get(p, kCpuDeci)) : 0;
        c.gpu_deci = get(p, kGpuValid) ? static_cast<int32_t>(get(p, kGpuDeci)) : 0;
        c.percent = percent_of(get(p, kDuty), get(p, kPeriod));
        ++c.states;
        c.due_ns = c.sent_ns + kEveryNs;
        return true;
    case Op::None: break;
    }
    return false;
}

} // namespace

void channel_state(Client &c, bool up) noexcept {
    c.open = up;
    c.waiting = c.gave_up = false;
    c.failures = 0;
    c.due_ns = 0;
    c.percent = ~0u;
    c.op = up ? Op::GetVersion : Op::None;
}

void receive(Client &c, const uint8_t *data, uint32_t length) noexcept {
    if (!c.waiting || length < kHeaderBytes || get(data) != kMagic || (get(data, 1) & 0xffff) != kVersion) return;
    const uint32_t header = get(data, 1) >> 16, payload = get(data, 5);
    if (header < kHeaderBytes || header > length || payload > length - header || get(data, 3) != c.seq) return;
    const auto status = static_cast<int32_t>(get(data, 4));
    c.waiting = false;
    if (status) c.last_status = status;
    if (status || get(data, 2) != static_cast<uint32_t>(c.op) || !answered(c, data + header, payload / 4))
        failed(c);
    else
        c.failures = 0;
}

void step(Client &c, uint64_t now_ns) noexcept {
    if (!c.open || c.gave_up || c.op == Op::None) return;
    if (c.waiting) {
        if (now_ns - c.sent_ns >= kAnswerNs) failed(c);
        return;
    }
    if (now_ns < c.due_ns) return;
    uint8_t m[kMaxRequest];
    uint32_t payload = 0;
    if (c.op == Op::SetProfile) {
        put(m + kHeaderBytes, 0, static_cast<uint32_t>(c.want));
        payload = 4;
    } else if (c.op == Op::SetControl) {
        put(m + kHeaderBytes, 0, kControlAuto);
        put(m + kHeaderBytes, 1, c.manual_pwm);
        payload = 8;
    }
    uint32_t seq = c.seq + 1;
    if (seq == 0) seq = 1;
    put(m, 0, kMagic);
    put(m, 1, kVersion | kHeaderBytes << 16);
    put(m, 2, static_cast<uint32_t>(c.op));
    put(m, 3, seq);
    put(m, 4, 0);
    put(m, 5, payload);
    if (c.send(c.ctx, m, kHeaderBytes + payload)) return;
    c.seq = seq;
    c.sent_ns = now_ns;
    c.waiting = true;
}

} // namespace malum::q8b_fan_svc
