#pragma once
/* The Wi-Fi driver for the Q8B's MT7925, only with boot-arg malum_q8b_wifi=1: without it the card is not
 * touched. Runs on a thread of its own. */

namespace malum::q8b_wifi {

void start_if_requested() noexcept;
/* Restart or power off: stops the card's DMA in the access point experiment; q8b_wifi_net does it otherwise. */
void quiesce() noexcept;

} // namespace malum::q8b_wifi
