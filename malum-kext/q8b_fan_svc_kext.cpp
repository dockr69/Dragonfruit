/* Kernel side of the ADSP firmware's fan service (q8b_fan_svc.hpp). Boot-arg malum_fan_svc: 1 reads the speed and the
 * temperatures every five seconds, 2 also chooses the firmware's quiet curve, 3 its performance curve. The link is run
 * by the audio thread, so this needs malum_q8b_audio=1. */
#include "q8b_fan_svc_kext.hpp"

#include "q8b_fan_svc.hpp"
#include "q8b_sensors.hpp"

namespace malum::q8b_fan_svc_kext {

namespace {

using namespace malum::q8b_fan_svc;

/* The service's messages have at most 2 KiB of payload; the ones used here have 72 bytes. */
constexpr uint32_t kBufferBytes = 1024, kBuffers = 4;

Client g_client;
q8b_adsp_link::Link *g_link = nullptr;
uint32_t g_states = 0, g_percent = 0;
bool g_gave_up = false;

int send(void *, const uint8_t *data, uint32_t length) {
    return qcom_glink_send(&g_link->glink, g_link->extra_channel, data, length);
}
void on_state(void *, QcomGlinkChannel *, int up) {
    klog("[Q8B-FAN] the ADSP's fan service is %s\n", up ? "there" : "gone");
    channel_state(g_client, up != 0);
}
void on_receive(void *, QcomGlinkChannel *, const uint8_t *data, uint32_t length) { receive(g_client, data, length); }

} // namespace

void add_channel(q8b_adsp_link::Link &l) noexcept {
    int mode = 0;
    (void)kpi_PE_parse_boot_argn("malum_fan_svc", &mode, sizeof(mode));
    if (mode < 1 || mode > 3 || g_link) return;
    auto *storage = static_cast<uint8_t *>(kpi_IOMallocData(kBufferBytes * kBuffers));
    if (!storage) return;
    g_link = &l;
    g_client.send = send;
    g_client.want = mode == 2 ? Profile::Quiet : mode == 3 ? Profile::Performance : Profile::Keep;
    l.extra = {kChannel, {on_state, on_receive}, nullptr, storage, kBufferBytes, kBuffers};
}

void step(uint64_t now_ns) noexcept {
    if (!g_link || g_link->stage != q8b_adsp_link::Stage::kReady) return;
    q8b_fan_svc::step(g_client, now_ns);
    const Client &c = g_client;
    if (c.gave_up != g_gave_up) {
        g_gave_up = c.gave_up;
        if (g_gave_up) {
            klog("[Q8B-FAN] the fan service is left alone (capabilities 0x%x, last status %d)\n", c.caps, c.last_status);
            publish_sensor(kFanKey, ~0u);
        }
    }
    if (c.states == g_states) return;
    const bool first = g_states == 0;
    g_states = c.states;
    if (!first && c.percent == g_percent) return;
    if (first || c.emergency)
        klog("[Q8B-FAN] service: %u%%, profile %u, emergency %u, CPU %d, GPU %d (1/10 C), last status %d\n", c.percent,
             c.profile, c.emergency, c.cpu_deci, c.gpu_deci, c.last_status);
    g_percent = c.percent;
    publish_sensor(kFanKey, c.percent);
}

} // namespace malum::q8b_fan_svc_kext
