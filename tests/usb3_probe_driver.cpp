// usb3_probe against host cases (tests/test_q8b_usb.py TestUsb3Probe): the register facts and field
// decoders of the read-only USB-3 probe (boot arg malum_usb3_probe). One case per host unittest.
#include "usb3_probe.hpp"

#include <cstdio>
#include <cstring>

using namespace malum;

#define CHECK(expr)                                                                                          \
    do {                                                                                                     \
        if (!(expr)) {                                                                                       \
            std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr);                                          \
            return false;                                                                                    \
        }                                                                                                    \
    } while (0)

namespace {

/* The addresses and offsets the header names, cross-checked against the sources it cites. */
bool addresses_match_sources() {
    CHECK(usb3_probe::kGhwparams3 == 0xc14cu);                  /* Linux core.h: DWC3_GHWPARAMS3 */
    CHECK(usb3_probe::kGusb3pipectl == 0xc2c0u);                /* Linux core.h: DWC3_GUSB3PIPECTL(0) */
    CHECK(usb3_probe::kDcfg == 0xc700u && usb3_probe::kDsts == 0xc70cu);
    CHECK(usb3_probe::kGccBase == 0x00100000ull);               /* sc8280xp.dtsi: gcc@100000 */
    CHECK(usb3_probe::kGccBytes == 0x1f0000ull);                /* sc8280xp.dtsi: reg size */
    CHECK(usb3_probe::kQmpPhyBase == 0x088eb000ull);            /* sc8280xp.dtsi: phy@88eb000 */
    CHECK(usb3_probe::kQmpPhyBytes == 0x4000ull);               /* sc8280xp.dtsi: reg size */
    /* The QMP PHY's USB3 PCS status, computed from the Linux offsets. */
    CHECK(usb3_probe::kPhyUsb3Pcs == 0x1400u);                  /* qmp_combo_offsets_v5.usb3_pcs */
    CHECK(usb3_probe::kPhyPcsStatus1 == 0x014u);                /* QPHY_V5_PCS_PCS_STATUS1 */
    CHECK(usb3_probe::kQmpPhyBase + usb3_probe::kPhyPcsStatus1Off == 0x088ec414ull);
    return true;
}

bool ssphy_ifc_decode() {
    /* GHWPARAMS3.SSPHY_IFC is bits 0:1; the upper bits of the register say nothing. */
    CHECK(usb3_probe::ssphy_ifc(0x00000000u) == 0u);
    CHECK(usb3_probe::ssphy_ifc(0x00000001u) == 1u);
    CHECK(usb3_probe::ssphy_ifc(0x00000002u) == 2u);
    CHECK(usb3_probe::ssphy_ifc(0x00102400u) == 0u); /* a PHYCFG-like value: field clear */
    CHECK(std::strcmp(usb3_probe::ssphy_ifc_name(0x00000000u), "dis") == 0);
    CHECK(std::strcmp(usb3_probe::ssphy_ifc_name(0x00000001u), "gen1") == 0);
    CHECK(std::strcmp(usb3_probe::ssphy_ifc_name(0x00000002u), "gen2") == 0);
    CHECK(std::strcmp(usb3_probe::ssphy_ifc_name(0x00000003u), "reserved") == 0);
    CHECK(std::strcmp(usb3_probe::ssphy_ifc_name(0xfffffffcu), "dis") == 0);
    return true;
}

bool susphy_bit() {
    CHECK(!usb3_probe::susphy(0x00000000u));
    CHECK(!usb3_probe::susphy((1u << 17) - 1u));
    CHECK(usb3_probe::susphy(1u << 17));
    CHECK(usb3_probe::susphy((1u << 17) | 0xc2c0u));
    return true;
}

bool speed_field_names() {
    CHECK(std::strcmp(usb3_probe::speed_name(usb3_probe::speed_field(0u)), "high") == 0);
    CHECK(std::strcmp(usb3_probe::speed_name(usb3_probe::speed_field(1u)), "full") == 0);
    CHECK(std::strcmp(usb3_probe::speed_name(usb3_probe::speed_field(2u)), "unknown") == 0);
    CHECK(std::strcmp(usb3_probe::speed_name(usb3_probe::speed_field(4u)), "super") == 0);
    CHECK(std::strcmp(usb3_probe::speed_name(usb3_probe::speed_field(5u)), "super-plus") == 0);
    CHECK(usb3_probe::speed_field(0x560004u) == 4u); /* the board's logged DSTS: SuperSpeed field */
    return true;
}

/* The PHY may be touched only when its power domain is on and every clock it needs is enabled and running. */
bool phy_gate() {
    using namespace usb3_probe;
    constexpr uint32_t kRun = kGccClkEn, kHalted = kGccClkEn | kGccClkOff;
    CHECK(kGccPhyClks[0] == 0xf010u && kGccPhyClks[1] == 0xf054u && kGccPhyClks[2] == 0xf058u &&
          kGccPhyClks[3] == 0xf05cu); /* gcc-sc8280xp.c: master, phy_aux, phy_com_aux, phy_pipe */
    const uint32_t good[kGccPhyClkCount] = {kRun, kRun, kRun, kRun};
    CHECK(phy_touchable(kGccGdscPwrOn, good));
    CHECK(!phy_touchable(0u, good));
    CHECK(!phy_touchable(kGccClkEn, good)); /* a wrong bit is not PWR_ON */
    const uint32_t stopped[] = {0u, kHalted, kGccClkOff};
    for (uint32_t i = 0; i < kGccPhyClkCount; ++i)
        for (uint32_t bad : stopped) {
            uint32_t clks[kGccPhyClkCount] = {kRun, kRun, kRun, kRun};
            clks[i] = bad;
            CHECK(!phy_touchable(kGccGdscPwrOn, clks));
        }
    return true;
}

/* malum_usb3: 1 asks for Gen 1, 2 for Gen 2; never more than the core's PHY interface can do. */
bool speed_choice() {
    using usb3_probe::dcfg_speed;
    CHECK(dcfg_speed(0u, 2u) == 0u);
    CHECK(dcfg_speed(1u, 0u) == 0u && dcfg_speed(2u, 0u) == 0u && dcfg_speed(2u, 3u) == 0u);
    CHECK(dcfg_speed(1u, 1u) == 4u && dcfg_speed(1u, 2u) == 4u);
    CHECK(dcfg_speed(2u, 1u) == 4u && dcfg_speed(2u, 0x10420086u) == 5u); /* the board's GHWPARAMS3 */
    CHECK(dcfg_speed(3u, 2u) == 0u);
    /* TLMM GPIO 166 (pinctrl-sc8280xp.c: io_reg = 0x4 + 0x1000 * id, input in bit 0) */
    CHECK(usb3_probe::kCcDirGpio == 0x0f1a6000ull && usb3_probe::kGpioIo == 4u);
    return true;
}

struct Case {
    const char *name;
    bool (*fn)();
};

const Case kCases[] = {
    {"addresses_match_sources", addresses_match_sources},
    {"ssphy_ifc_decode", ssphy_ifc_decode},
    {"susphy_bit", susphy_bit},
    {"speed_field_names", speed_field_names},
    {"phy_gate", phy_gate},
    {"speed_choice", speed_choice},
};

} // namespace

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    for (const Case &c : kCases)
        if (std::strcmp(c.name, argv[1]) == 0) return c.fn() ? 0 : 1;
    std::fprintf(stderr, "unknown case %s\n", argv[1]);
    return 2;
}
