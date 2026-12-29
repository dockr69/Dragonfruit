#pragma once
/* What the board measures, for programs without rights of their own: properties of IOResources (ioreg -c IOResources). */
#include "vma2_kpi.hpp"

namespace malum {

inline constexpr const char *kTemperatureKey = "MalumTemperature"; /* hottest sensor, 1/10 degrees C */
inline constexpr const char *kFanKey = "MalumFanPercent";          /* over 100: not known */

inline void publish_sensor(const char *key, uint32_t value) noexcept {
    if (IOService *s = kpi_IOService_getResourceService()) (void)kpi_IORegistryEntry_setPropU64(s, key, value, 32u);
}

} // namespace malum
