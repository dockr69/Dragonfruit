#pragma once
/* First contact with the SC8280XP video codec (boot-arg malum_q8b_video, off by default): =1 reads the GCC and
 * videocc registers of its clocks and power switches; =2 then powers the codec's controller, reads its hardware
 * version and undoes every change. No firmware is loaded and nothing is decoded. */
namespace malum::q8b_video_probe {
void run_if_requested(bool gop_found) noexcept;
}
