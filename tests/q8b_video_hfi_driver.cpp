// Host tests of the Venus/Iris HFI Gen1 start-up messages (malum-kext/q8b_video_hfi.hpp).
#include "q8b_video_hfi.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>

using namespace malum::q8b_video_hfi;

namespace {

int g_failed = 0;

#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            std::printf("FAIL line %d: %s\n", __LINE__, #c);                                                           \
            ++g_failed;                                                                                                \
        }                                                                                                              \
    } while (0)

void pass(const char *name, int failed_before) {
    if (g_failed == failed_before) std::printf("PASS %s\n", name);
}

bool words(const Packet &p, const uint32_t *w, uint32_t n) {
    return p.size == n * 4u && std::memcmp(p.word, w, n * 4u) == 0;
}

void commands() {
    const int before = g_failed;
    const uint32_t init[] = {12, 0x10001, 1};
    const uint32_t version[] = {16, 0x10006, 1, 6};
    const uint32_t open[] = {20, 0x10007, 0x1234, 2, 0x4000};
    const uint32_t close[] = {12, 0x10008, 0x1234};
    CHECK(words(sys_init(), init, 3));
    CHECK(words(get_image_version(), version, 4));
    CHECK(words(session_open(0x1234, Codec::kVp9), open, 5));
    CHECK(words(session_close(0x1234), close, 3));
    CHECK(session_open(1, Codec::kH264).word[4] == 0x2u && session_open(1, Codec::kHevc).word[4] == 0x2000u);
    pass("commands", before);
}

Error parse_words(const uint32_t *w, uint32_t n, Response &r) { return parse(w, n * 4u, r); }

void replies() {
    const int before = g_failed;
    Response r;
    const uint32_t init[] = {16, 0x20001, 0, 0};
    CHECK(parse_words(init, 4, r) == Error::kNone && r.kind == Kind::kSysInit && r.error_type == 0);
    const uint32_t failed[] = {16, 0x20001, 0x1001, 0};
    CHECK(parse_words(failed, 4, r) == Error::kFirmware && r.error_type == 0x1001);
    const uint32_t open[] = {20, 0x20006, 7, 0, 0};
    CHECK(parse_words(open, 5, r) == Error::kNone && r.kind == Kind::kSessionOpen && r.session_id == 7);
    const uint32_t close[] = {16, 0x20007, 7, 0};
    CHECK(parse_words(close, 4, r) == Error::kNone && r.kind == Kind::kSessionClose && r.session_id == 7);
    const uint32_t event[] = {24, 0x21001, 7, 0x2, 0x1003, 0};
    CHECK(parse_words(event, 6, r) == Error::kNone && r.kind == Kind::kEvent && r.event == kEventSessionError &&
          r.session_id == 7 && r.error_type == 0x1003);
    pass("replies", before);
}

void version_string() {
    const int before = g_failed;
    uint32_t w[4 + 40] = {sizeof(w), 0x2000a, 1, 6};
    const char text[] = "14:VIDEO.VPU.1.0\0:PROD\x01";
    std::memcpy(&w[4], text, sizeof(text));
    Response r;
    CHECK(parse(w, sizeof(w), r) == Error::kNone && r.kind == Kind::kImageVersion);
    CHECK(std::strncmp(r.version, "14:VIDEO.VPU.1.0 :PROD ", 23) == 0);
    /* a string that fills far more than the answer can hold stays terminated */
    uint32_t big[4 + 100] = {sizeof(big), 0x2000a, 1, 6};
    std::memset(&big[4], 'x', 400);
    CHECK(parse(big, sizeof(big), r) == Error::kNone && std::strlen(r.version) == sizeof(r.version) - 1);
    /* the text ends with the packet, not with the buffer */
    uint32_t cut[6] = {20, 0x2000a, 1, 6, 0x64636261, 0x7a7a7a7a};
    CHECK(parse(cut, sizeof(cut), r) == Error::kNone && std::strcmp(r.version, "abcd") == 0);
    pass("version_string", before);
}

void bad_packets() {
    const int before = g_failed;
    Response r;
    const uint32_t init[] = {16, 0x20001, 0, 0};
    CHECK(parse(init, 7, r) == Error::kShort);
    CHECK(parse(init, 12, r) == Error::kLength); /* says more than was received */
    CHECK(parse(nullptr, 16, r) == Error::kShort);
    const uint32_t tiny[] = {4, 0x20001, 0, 0};
    CHECK(parse_words(tiny, 4, r) == Error::kLength);
    static uint32_t huge[512] = {1028, 0x20001};
    CHECK(parse(huge, sizeof(huge), r) == Error::kLength);
    const struct {
        uint32_t type, min;
    } types[] = {{0x20001, 16}, {0x20006, 20}, {0x20007, 16}, {0x2000a, 20}, {0x21001, 24}};
    for (const auto &t : types) {
        uint32_t w[8] = {t.min - 1, t.type, 1, 6};
        CHECK(parse(w, sizeof(w), r) == Error::kLength && r.kind == Kind::kNone);
    }
    const uint32_t unknown[] = {16, 0x20002, 0, 0};
    CHECK(parse_words(unknown, 4, r) == Error::kType);
    const uint32_t other_property[] = {20, 0x2000a, 1, 5, 0};
    CHECK(parse_words(other_property, 5, r) == Error::kProperty);
    const uint32_t two_properties[] = {20, 0x2000a, 2, 6, 0};
    CHECK(parse_words(two_properties, 5, r) == Error::kProperty);
    pass("bad_packets", before);
}

void answers_the_question() {
    const int before = g_failed;
    Response r;
    const uint32_t open[] = {20, 0x20006, 7, 0, 0};
    CHECK(parse_words(open, 5, r) == Error::kNone);
    CHECK(answers(r, session_open(7, Codec::kVp9)));
    CHECK(!answers(r, session_open(8, Codec::kVp9)) && !answers(r, session_close(7)) && !answers(r, sys_init()));
    const uint32_t init[] = {16, 0x20001, 0, 0};
    CHECK(parse_words(init, 4, r) == Error::kNone && answers(r, sys_init()) && !answers(r, get_image_version()));
    pass("answers_the_question", before);
}

} // namespace

int main() {
    commands();
    replies();
    version_string();
    bad_packets();
    answers_the_question();
    return g_failed ? 1 : 0;
}
