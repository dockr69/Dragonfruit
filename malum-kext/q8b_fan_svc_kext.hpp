#pragma once
/* The ADSP firmware's fan service in the kernel (q8b_fan_svc_kext.cpp). */
#include <stdint.h>

#include "q8b_adsp_link.hpp"

namespace malum::q8b_fan_svc_kext {

/* Before link::start: the service's channel, if malum_fan_svc asks for it. */
void add_channel(q8b_adsp_link::Link &l) noexcept;
/* On the thread that runs the link once it is ready (q8b_audio_kext.cpp). */
void step(uint64_t now_ns) noexcept;

} // namespace malum::q8b_fan_svc_kext
