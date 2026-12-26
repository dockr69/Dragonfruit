#pragma once
/* USB 3 values (boot arg malum_usb3_probe): the register facts of the read-only probe, as pure
 * constants and decoders so the host tests check them (tests/usb3_probe_driver.cpp). Every address
 * and field position below was looked up in the source it names.
 *
 * DWC3 core (the block usb_q8b already maps): GHWPARAMS3, GUSB3PIPECTL, DCFG, DSTS — Linux
 * drivers/usb/dwc3/core.h. GCC (sc8280xp.dtsi "gcc: clock-controller@100000"): the USB30_PRIM GDSC and
 * the four clocks of the USB3 PHY — Linux drivers/clk/qcom/gcc-sc8280xp.c, drivers/clk/qcom/gdsc.c. QMP PHY
 * (sc8280xp.dtsi "usb_0_qmpphy: phy@88eb000"): the USB3 PCS status — Linux
 * drivers/phy/qualcomm/phy-qcom-qmp-combo.c (qmp_combo_offsets_v5), phy-qcom-qmp-pcs-v5.h,
 * phy-qcom-qmp.h.
 *
 * The PHY block is not mapped by the kext and may sit behind an off power domain or clock: reading a
 * clockless PHY register can hang the bus. The probe reads the GCC first and touches the PHY
 * only when phy_touchable says the domain is on and all four clocks run.
 * Connector orientation (TLMM GPIO 166) is not probed at all: the SMB2351's CC_OUT behaviour after the
 * UEFI handover has no proven source. */

#include <stdint.h>

namespace malum::usb3_probe {

/* ---- DWC3 core registers: offsets within the core block (Linux core.h:117, 143) ---- */
inline constexpr uint32_t kGhwparams3 = 0xc14cu, kGusb3pipectl = 0xc2c0u, kDcfg = 0xc700u, kDsts = 0xc70cu;

/* GHWPARAMS3.SSPHY_IFC, bits 0:1 (core.h:376-379): 0 = no SuperSpeed PHY, 1 = Gen1, 2 = Gen2 (DWC_usb31
 * only; the board reports GSNPSID 0x33313130). */
inline constexpr uint32_t ssphy_ifc(uint32_t v) noexcept { return v & 3u; }
inline const char *ssphy_ifc_name(uint32_t v) noexcept {
    switch (ssphy_ifc(v)) {
    case 0u:
        return "dis";
    case 1u:
        return "gen1";
    case 2u:
        return "gen2";
    default:
        return "reserved";
    }
}

/* GUSB3PIPECTL.SUSPHY, bit 17 (core.h:335): the SuperSpeed PHY is suspended (U3). */
inline constexpr bool susphy(uint32_t v) noexcept { return ((v >> 17) & 1u) != 0u; }

/* DCFG speed and DSTS ConnectSpd, bits 2:0 (Linux core.h: DWC3_DCFG_*SPEED, DWC3_DSTS_*SPEED). */
inline constexpr uint32_t speed_field(uint32_t v) noexcept { return v & 7u; }
inline const char *speed_name(uint32_t spd) noexcept {
    switch (spd) {
    case 0u:
        return "high";
    case 1u:
        return "full";
    case 4u:
        return "super";
    case 5u:
        return "super-plus";
    default:
        return "unknown";
    }
}

/* ---- GCC block: base and size from sc8280xp.dtsi, register offsets from the Linux clock driver ---- */
inline constexpr uint64_t kGccBase = 0x00100000ull, kGccBytes = 0x1f0000ull;
/* USB30_PRIM_GDSC: .gdscr 0xf004 (gcc-sc8280xp.c usb30_prim_gdsc); powered = PWR_ON bit 31 set
 * (gdsc.c gdsc_check_status, PWR_ON_MASK; this GDSC has no POLL_CFG_GDSCR and no gds_hw_ctrl). */
inline constexpr uint32_t kGccGdsc = 0xf004u, kGccGdscPwrOn = 1u << 31;
/* The clocks the PHY needs (gcc-sc8280xp.c, enable and halt register alike): GCC_USB30_PRIM_MASTER_CLK,
 * GCC_USB3_PRIM_PHY_AUX_CLK, _COM_AUX_CLK and _PIPE_CLK. Bit 0 enables, bit 31 (CLK_OFF) says it stands still. */
inline constexpr uint32_t kGccPhyClkCount = 4u;
inline constexpr uint32_t kGccPhyClks[kGccPhyClkCount] = {0xf010u, 0xf054u, 0xf058u, 0xf05cu};
inline constexpr const char *kGccPhyClkNames[kGccPhyClkCount] = {"master", "phy_aux", "phy_com_aux", "phy_pipe"};
inline constexpr uint32_t kGccClkEn = 1u, kGccClkOff = 1u << 31;

/* ---- QMP PHY block: base and size from sc8280xp.dtsi, offsets from the Linux PHY driver ---- */
inline constexpr uint64_t kQmpPhyBase = 0x088eb000ull, kQmpPhyBytes = 0x4000ull;
/* The USB3 PCS block sits at +0x1400 (phy-qcom-qmp-combo.c qmp_combo_offsets_v5.usb3_pcs);
 * PCS_STATUS1 at +0x014 within it (phy-qcom-qmp-pcs-v5.h QPHY_V5_PCS_PCS_STATUS1): absolute
 * 0x088ec414. PHYSTATUS, bit 6 (phy-qcom-qmp.h), reads 0 once the PHY is ready. */
inline constexpr uint32_t kPhyUsb3Pcs = 0x1400u, kPhyPcsStatus1 = 0x014u, kPhyPhyStatus = 1u << 6;
inline constexpr uint32_t kPhyPcsStatus1Off = kPhyUsb3Pcs + kPhyPcsStatus1; /* 0x1414 */

/* A PHY read with the domain or a clock off can hang the bus. An enabled clock can still stand still (the pipe
 * clock comes from the PHY itself), so CLK_OFF counts too. */
inline constexpr bool phy_touchable(uint32_t gdsc, const uint32_t (&clks)[kGccPhyClkCount]) noexcept {
    for (uint32_t v : clks)
        if ((v & (kGccClkEn | kGccClkOff)) != kGccClkEn) return false;
    return (gdsc & kGccGdscPwrOn) != 0u;
}

} // namespace malum::usb3_probe
