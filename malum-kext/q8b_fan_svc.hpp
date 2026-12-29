#pragma once
/* The fan service of Radxa's ADSP firmware, which runs the fan while the ADSP is up: GLINK channel RADXA_SVC_ADSP_APPS,
 * one request at a time. Free of kernel calls (host-tested in tests/q8b_fan_svc_driver.cpp). Message layout and numbers:
 * facts from Radxa's Linux driver (Armbian patch 0194), no code taken; docs/research/2026-12-23-q8b-fan.md. */
#include <stdint.h>

namespace malum::q8b_fan_svc {

inline constexpr const char *kChannel = "RADXA_SVC_ADSP_APPS";
inline constexpr uint32_t kHeaderBytes = 24, kMaxRequest = kHeaderBytes + 8;
inline constexpr uint64_t kAnswerNs = 5000000000ull, kEveryNs = 5000000000ull;
inline constexpr uint32_t kMaxFailures = 3; /* in a row, then it is left alone */

enum class Profile : uint32_t { Quiet = 0, Performance = 1, Keep = 2 };
enum class Op : uint32_t {
    None = 0,
    GetVersion = 0x02,
    SetProfile = 0x10,
    GetState = 0x50,
    SetControl = 0x51,
    GetControl = 0x52,
};

struct Client {
    /* 0: sent; anything else: not now, step() tries again */
    int (*send)(void *ctx, const uint8_t *data, uint32_t length) = nullptr;
    void *ctx = nullptr;
    Profile want = Profile::Keep;

    bool open = false, gave_up = false, waiting = false;
    Op op = Op::None; /* the one waiting for its answer, or due next */
    uint32_t seq = 0, failures = 0, caps = 0, manual_pwm = 0;
    int32_t last_status = 0; /* of the last request the service refused */
    uint64_t sent_ns = 0, due_ns = 0;
    /* what it said last */
    uint32_t states = 0; /* answers to GetState so far */
    uint32_t profile = ~0u, percent = ~0u, emergency = 0;
    int32_t cpu_deci = 0, gpu_deci = 0; /* 0: not valid */
};

/* The channel opened or closed. */
void channel_state(Client &c, bool up) noexcept;
/* A message from the service; anything that is not the awaited answer is ignored. */
void receive(Client &c, const uint8_t *data, uint32_t length) noexcept;
/* Sends what is due. Not from within receive(). */
void step(Client &c, uint64_t now_ns) noexcept;

} // namespace malum::q8b_fan_svc
