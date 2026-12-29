#pragma once
/* Kernel side of the HDMI replug watch (q8b_dp_replug.hpp), boot-arg malum_dp_replug: 0 (default) off, 1 watch and
 * log, 2 also retrain. */
namespace malum::q8b_dp_replug_kext {
/* Only with UEFI's framebuffer found: then the DP2 block is clocked and safe to read. */
void start_if_requested() noexcept;
}
