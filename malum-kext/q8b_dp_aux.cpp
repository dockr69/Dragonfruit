/* Native AUX transactions of the Q8B's DisplayPort controller 2; see q8b_dp_aux.hpp. */
#include "q8b_dp_aux.hpp"

namespace malum::q8b_dp {

namespace {

constexpr uint32_t kIntrStatus = 0x20;  // ahb: each event has status bit n, ack n + 1, mask n + 2
constexpr uint32_t kAuxCtrl = 0x30, kAuxData = 0x34, kAuxTrans = 0x38, kPhyIntrClear = 0x4c;  // aux
constexpr uint32_t kAuxEnable = 1u << 0, kGo = 1u << 9;
constexpr uint32_t kDataRead = 1u << 0, kDataIndexWrite = 1u << 31;
constexpr uint32_t kDone = 1u << 3;
/* wrong address, timeout, NACK/DEFER, wrong count, I2C NACK and DEFER, PLL unlocked, AUX error */
constexpr uint32_t kErrors = 1u << 6 | 1u << 9 | 1u << 12 | 1u << 15 | 1u << 18 | 1u << 21 | 1u << 24 | 1u << 27;
constexpr uint32_t kAcks = (kDone | kErrors) << 1, kMasks = (kDone | kErrors) << 2;

constexpr uint32_t kAttempts = 7;  // the standard asks a source to repeat a deferred request at least this often
constexpr uint32_t kWaitUs = 10000, kPollUs = 50, kRetryUs = 1000;

void push(const Bus &b, uint32_t byte, uint32_t flags) {
    b.wr(b.ctx, Region::kAux, kAuxData, byte << 8 | flags);
}

Aux once(const Bus &b, bool read, uint32_t addr, uint8_t *data, uint32_t len, uint32_t masks) {
    push(b, (read ? 0x10u : 0u) | (addr >> 16 & 0xf), kDataIndexWrite);
    push(b, addr >> 8 & 0xff, 0);
    push(b, addr & 0xff, 0);
    push(b, len - 1, 0);
    if (!read)
        for (uint32_t i = 0; i < len; ++i) push(b, data[i], 0);
    b.wr(b.ctx, Region::kAux, kAuxTrans, 0);
    b.wr(b.ctx, Region::kAux, kPhyIntrClear, 0x1f);
    b.wr(b.ctx, Region::kAux, kPhyIntrClear, 0x9f);
    b.wr(b.ctx, Region::kAux, kPhyIntrClear, 0);
    /* Linux runs with these events unmasked; whether the status latches otherwise is not known. */
    b.wr(b.ctx, Region::kAhb, kIntrStatus, masks | kMasks | kAcks);
    b.wr(b.ctx, Region::kAux, kAuxTrans, kGo);

    uint32_t status = 0;
    for (uint32_t waited = 0; waited < kWaitUs; waited += kPollUs) {
        status = b.rd(b.ctx, Region::kAhb, kIntrStatus) & (kDone | kErrors);
        if (status) break;
        b.delay_us(b.ctx, kPollUs);
    }
    b.wr(b.ctx, Region::kAux, kAuxTrans, 0);
    b.wr(b.ctx, Region::kAhb, kIntrStatus, masks | status << 1);
    if (!status) return Aux::kTimeout;
    if (status & kErrors) return Aux::kRefused;
    if (!read) return Aux::kOk;

    b.wr(b.ctx, Region::kAux, kAuxData, kDataIndexWrite | kDataRead);
    (void)b.rd(b.ctx, Region::kAux, kAuxData);  // the first word is not data
    for (uint32_t i = 0; i < len; ++i) {
        const uint32_t v = b.rd(b.ctx, Region::kAux, kAuxData);
        if ((v >> 16 & 0xff) != i) return Aux::kShortReply;
        data[i] = static_cast<uint8_t>(v >> 8);
    }
    return Aux::kOk;
}

Aux transfer(const Bus &b, bool read, uint32_t addr, uint8_t *data, uint32_t len) {
    if (!b.rd || !b.wr || !b.delay_us || !data || !len || len > kAuxMaxBytes || addr > 0xfffffu)
        return Aux::kBadArgument;
    if (!(b.rd(b.ctx, Region::kAux, kAuxCtrl) & kAuxEnable)) return Aux::kOff;
    const uint32_t masks = b.rd(b.ctx, Region::kAhb, kIntrStatus) & kMasks;
    Aux result = Aux::kTimeout;
    for (uint32_t attempt = 0; attempt < kAttempts; ++attempt) {
        result = once(b, read, addr, data, len, masks);
        if (result == Aux::kOk) break;
        b.delay_us(b.ctx, kRetryUs);
    }
    return result;
}

} // namespace

Aux dpcd_read(const Bus &b, uint32_t addr, uint8_t *data, uint32_t len) noexcept {
    return transfer(b, true, addr, data, len);
}

Aux dpcd_write(const Bus &b, uint32_t addr, const uint8_t *data, uint32_t len) noexcept {
    return transfer(b, false, addr, const_cast<uint8_t *>(data), len);  // not written to when read is false
}

} // namespace malum::q8b_dp
