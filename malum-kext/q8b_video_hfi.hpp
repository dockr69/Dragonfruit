#pragma once
/* The Venus/Iris HFI Gen1 messages of the start-up: system init, firmware version, session open and close, and the
 * check of the firmware's answers. Pure logic, no queues and no registers; nothing in the kext calls it yet
 * (host tests: tests/test_q8b_video.py).
 *
 * Gen1 is what linux-firmware's qcom/vpu/vpu20_p4.mbn (VIDEO.VPU.1.0) speaks and what Linux uses for SC8280XP
 * through its sm8250 data; a Gen2 image (vpu20_p4_gen2_s6.mbn) speaks another protocol. Message numbers and
 * layouts are facts from Linux drivers/media/platform/qcom/iris (iris_hfi_gen1_*); no code from it is copied. */

#include <stdint.h>

namespace malum::q8b_video_hfi {

inline constexpr uint32_t kCmdSysInit = 0x10001, kCmdSysGetProperty = 0x10006, kCmdSessionInit = 0x10007,
                          kCmdSessionEnd = 0x10008;
inline constexpr uint32_t kMsgSysInit = 0x20001, kMsgSessionInit = 0x20006, kMsgSessionEnd = 0x20007,
                          kMsgPropertyInfo = 0x2000a, kMsgEvent = 0x21001;
inline constexpr uint32_t kArchOx = 1, kDomainDecoder = 2, kPropertyImageVersion = 6;
inline constexpr uint32_t kEventSysError = 1, kEventSessionError = 2;
inline constexpr uint32_t kMaxPacket = 1024; /* one queue slot */

enum class Codec : uint32_t { kH264 = 0x2, kHevc = 0x2000, kVp9 = 0x4000 };

struct Packet {
    uint32_t word[5];
    uint32_t size; /* bytes, as word[0] */
};

inline Packet sys_init() noexcept {
    return {{12, kCmdSysInit, kArchOx}, 12};
}
inline Packet get_image_version() noexcept {
    return {{16, kCmdSysGetProperty, 1, kPropertyImageVersion}, 16};
}
inline Packet session_open(uint32_t session, Codec codec) noexcept {
    return {{20, kCmdSessionInit, session, kDomainDecoder, static_cast<uint32_t>(codec)}, 20};
}
inline Packet session_close(uint32_t session) noexcept {
    return {{12, kCmdSessionEnd, session}, 12};
}

enum class Kind : uint8_t { kNone, kSysInit, kImageVersion, kSessionOpen, kSessionClose, kEvent };
enum class Error : uint8_t {
    kNone,
    kShort,    /* not even a header */
    kLength,   /* the size word is impossible for what arrived or for this message */
    kType,     /* a message the start-up does not expect */
    kProperty, /* not the one property asked for */
    kFirmware, /* a well-formed refusal: Response::error_type */
};

struct Response {
    Kind kind;
    uint32_t session_id;
    uint32_t error_type;
    uint32_t event;    /* kEvent: kEventSysError, kEventSessionError or a later stage's */
    char version[128]; /* kImageVersion: printable, terminated */
};

/* `len` is how much of `data` the queue handed over. Nothing past it, or past the size word, is read. */
inline Error parse(const void *data, uint32_t len, Response &out) noexcept {
    out = Response{};
    if (!data || len < 8) return Error::kShort;
    const auto *bytes = static_cast<const uint8_t *>(data);
    const auto word = [bytes](uint32_t i) {
        uint32_t v;
        __builtin_memcpy(&v, bytes + i * 4u, sizeof(v));
        return v;
    };
    const uint32_t size = word(0), type = word(1);
    if (size < 8 || size > len || size > kMaxPacket) return Error::kLength;
    Kind kind;
    uint32_t min;
    switch (type) {
    case kMsgSysInit:
        kind = Kind::kSysInit, min = 16;
        break;
    case kMsgSessionInit:
        kind = Kind::kSessionOpen, min = 20;
        break;
    case kMsgSessionEnd:
        kind = Kind::kSessionClose, min = 16;
        break;
    case kMsgPropertyInfo:
        kind = Kind::kImageVersion, min = 20;
        break;
    case kMsgEvent:
        kind = Kind::kEvent, min = 24;
        break;
    default:
        return Error::kType;
    }
    if (size < min) return Error::kLength;
    if (kind == Kind::kImageVersion) {
        if (word(2) != 1 || word(3) != kPropertyImageVersion) return Error::kProperty;
        uint32_t n = size - 16;
        if (n > sizeof(out.version) - 1) n = sizeof(out.version) - 1;
        for (uint32_t i = 0; i < n; ++i) {
            const uint8_t c = bytes[16 + i];
            out.version[i] = (c >= 0x20 && c < 0x7f) ? static_cast<char>(c) : ' ';
        }
    } else if (kind == Kind::kSysInit) {
        out.error_type = word(2);
    } else {
        out.session_id = word(2);
        if (kind == Kind::kEvent) {
            out.event = word(3);
            out.error_type = word(4);
        } else {
            out.error_type = word(3);
        }
    }
    out.kind = kind;
    return kind != Kind::kEvent && out.error_type ? Error::kFirmware : Error::kNone;
}

/* True when `r` is the answer to `cmd`: the matching message, for the same session. */
inline bool answers(const Response &r, const Packet &cmd) noexcept {
    switch (cmd.word[1]) {
    case kCmdSysInit:
        return r.kind == Kind::kSysInit;
    case kCmdSysGetProperty:
        return r.kind == Kind::kImageVersion;
    case kCmdSessionInit:
        return r.kind == Kind::kSessionOpen && r.session_id == cmd.word[2];
    case kCmdSessionEnd:
        return r.kind == Kind::kSessionClose && r.session_id == cmd.word[2];
    default:
        return false;
    }
}

} // namespace malum::q8b_video_hfi
