"""Host tests for the Q8B USB gadget: DWC3 device-mode primitives and driver (malum-kext/dwc3_*)."""
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent
KEXT = TESTS.parent / "malum-kext"
sys.path.insert(0, str(KEXT))


def build_driver(test_class):
    cxx = shutil.which("clang++") or shutil.which("g++")
    if not cxx:
        raise unittest.SkipTest("no host C++ compiler")
    tmp = tempfile.TemporaryDirectory()
    test_class.addClassCleanup(tmp.cleanup)
    exe = Path(tmp.name) / "dwc3_driver"
    subprocess.run(
        [cxx, "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", "-I", KEXT,
         TESTS / "dwc3_driver.cpp", KEXT / "dwc3_proto.cpp", "-o", exe],
        check=True,
    )
    return exe


def build_dev_driver(test_class):
    """dwc3_dev against the register model in tests/dwc3_dev_driver.cpp."""
    cxx = shutil.which("clang++") or shutil.which("g++")
    if not cxx:
        raise unittest.SkipTest("no host C++ compiler")
    tmp = tempfile.TemporaryDirectory()
    test_class.addClassCleanup(tmp.cleanup)
    exe = Path(tmp.name) / "dwc3_dev_driver"
    subprocess.run(
        [cxx, "-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-I", KEXT,
         TESTS / "dwc3_dev_driver.cpp", KEXT / "dwc3_dev.cpp", KEXT / "dwc3_proto.cpp", "-o", exe],
        check=True,
    )
    return exe


class TestUsbEpq(unittest.TestCase):
    """The per-endpoint request FIFO under usbdev_q8b (final review findings 4 and 5)."""

    @classmethod
    def setUpClass(cls):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.exe = Path(tmp.name) / "usb_epq_driver"
        subprocess.run([cxx, "-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-I", KEXT,
                        TESTS / "usb_epq_driver.cpp", "-o", cls.exe], check=True)

    def run_case(self, name):
        result = subprocess.run([self.exe, name], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_stale_completion_is_dropped(self):
        self.run_case("stale_completion_is_dropped")

    def test_flush_does_not_start_requeued_requests(self):
        self.run_case("flush_does_not_start_requeued_requests")

    def test_refused_start_with_requeue_is_bounded(self):
        self.run_case("refused_start_with_requeue_is_bounded")

    def test_flush_without_restart_keeps_queue(self):
        self.run_case("flush_without_restart_keeps_queue")

    def test_depth_keeps_four_in_flight(self):
        self.run_case("depth_keeps_four_in_flight")

    def test_depth_flush_hands_back_once(self):
        self.run_case("depth_flush_hands_back_once")

    def test_depth_refusal_keeps_the_order(self):
        self.run_case("depth_refusal_keeps_the_order")


class TestUsbStats(unittest.TestCase):
    """The per-direction throughput counters under usbdev_q8b (boot arg malum_usb_stats=1)."""

    @classmethod
    def setUpClass(cls):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.exe = Path(tmp.name) / "usb_stats_driver"
        subprocess.run([cxx, "-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-I", KEXT,
                        TESTS / "usb_stats_driver.cpp", "-o", cls.exe], check=True)

    def run_case(self, name):
        result = subprocess.run([self.exe, name], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        return result.stdout

    def test_ring_cap(self):
        self.run_case("ring_cap")

    def test_ring_median_odd_even(self):
        self.run_case("ring_median_odd_even")

    def test_window_counts_and_sizes(self):
        self.run_case("window_counts_and_sizes")

    def test_one_line_per_window(self):
        self.run_case("one_line_per_window")

    def test_quiet_window_says_nothing(self):
        self.run_case("quiet_window_says_nothing")

    def test_wait_gap_recorded(self):
        self.run_case("wait_gap_recorded")

    def test_flush_clears_pending_wait(self):
        self.run_case("flush_clears_pending_wait")

    def test_directions_are_separate(self):
        self.run_case("directions_are_separate")

    def test_ntb_numbers(self):
        self.run_case("ntb_numbers")

    def test_ntb_abort_forgets_time(self):
        self.run_case("ntb_abort_forgets_time")

    def test_ntb_datagram_count(self):
        self.run_case("ntb_datagram_count")

    def test_ntb_datagram_count_apple(self):
        self.run_case("ntb_datagram_count_apple")

    def test_ntb_input_size_request(self):
        self.run_case("ntb_input_size_request")


class TestUsb3Probe(unittest.TestCase):
    """The read-only USB-3 probe's register facts and decoders (boot arg malum_usb3_probe)."""

    @classmethod
    def setUpClass(cls):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.exe = Path(tmp.name) / "usb3_probe_driver"
        subprocess.run([cxx, "-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-I", KEXT,
                        TESTS / "usb3_probe_driver.cpp", "-o", cls.exe], check=True)

    def run_case(self, name):
        result = subprocess.run([self.exe, name], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_addresses_match_sources(self):
        self.run_case("addresses_match_sources")

    def test_ssphy_ifc_decode(self):
        self.run_case("ssphy_ifc_decode")

    def test_susphy_bit(self):
        self.run_case("susphy_bit")

    def test_speed_field_names(self):
        self.run_case("speed_field_names")

    def test_phy_gate(self):
        self.run_case("phy_gate")

    def test_speed_choice(self):
        self.run_case("speed_choice")


class TestDwc3Ring(unittest.TestCase):
    """Several requests per bulk endpoint (boot arg malum_usb_queue) against a model of a TRB ring."""

    @classmethod
    def setUpClass(cls):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.exe = Path(tmp.name) / "dwc3_ring_driver"
        subprocess.run([cxx, "-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-I", KEXT,
                        TESTS / "dwc3_ring_driver.cpp", KEXT / "dwc3_dev.cpp", KEXT / "dwc3_proto.cpp",
                        "-o", cls.exe], check=True)

    def run_case(self, name):
        result = subprocess.run([self.exe, name], capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_queues_ahead(self):
        self.run_case("queues_ahead")

    def test_completions_follow_the_trbs(self):
        self.run_case("completions_follow_the_trbs")

    def test_ring_wraps(self):
        self.run_case("ring_wraps")

    def test_reap_counts_tell_a_dry_ring(self):
        self.run_case("reap_counts_tell_a_dry_ring")

    def test_zlp_pairs_cross_the_link(self):
        self.run_case("zlp_pairs_cross_the_link")

    def test_short_out_packet_in_the_middle(self):
        self.run_case("short_out_packet_in_the_middle")

    def test_abort_with_several_in_flight(self):
        self.run_case("abort_with_several_in_flight")

    def test_reset_and_disconnect_while_busy(self):
        self.run_case("reset_and_disconnect_while_busy")

    def test_stall_deactivate_and_halt_end_transfers(self):
        self.run_case("stall_deactivate_and_halt_end_transfers")

    def test_update_failure_hands_everything_back(self):
        self.run_case("update_failure_hands_everything_back")

    def test_same_at_superspeed(self):
        self.run_case("same_at_superspeed")

    def test_many_completions_in_one_poll(self):
        self.run_case("many_completions_in_one_poll")

    def test_init_needs_a_ring(self):
        self.run_case("init_needs_a_ring")

    def test_fifo_and_backend_agree(self):
        self.run_case("fifo_and_backend_agree")


class TestDwc3Dev(unittest.TestCase):
    """The device-mode driver's register sequences and event handling (plan Task 6)."""

    @classmethod
    def setUpClass(cls):
        cls.exe = build_dev_driver(cls)

    def run_case(self, name):
        result = subprocess.run([self.exe, name], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_single_request_trace_unchanged(self):
        self.run_case("single_request_trace_unchanged")

    def test_init_sequence(self):
        self.run_case("init_sequence")

    def test_soft_reset_timeout_is_bounded(self):
        self.run_case("soft_reset_timeout_is_bounded")

    def test_full_speed_uses_mps_64(self):
        self.run_case("full_speed_uses_mps_64")

    def test_reset_returns_ep0_to_setup(self):
        self.run_case("reset_returns_ep0_to_setup")

    def test_disconnect_halts_the_controller(self):
        """Leaving the bus (also before power-off) clears RUN_STOP and waits for DSTS.DEVCTRLHLT."""
        self.run_case("disconnect_halts_the_controller")

    def test_halt_acks_events_and_latches(self):
        """Shutdown halt: pending events acknowledged so the core halts; later connects stay off the bus."""
        self.run_case("halt_acks_events_and_latches")

    def test_halt_falls_back_to_soft_reset(self):
        """No DEVCTRLHLT in time: a core soft reset stops the DMA and halt() reports it."""
        self.run_case("halt_falls_back_to_soft_reset")

    def test_disconnect_ends_transfers(self):
        self.run_case("disconnect_ends_transfers")

    def test_silent_host_replugs(self):
        self.run_case("silent_host_replugs")

    def test_live_host_is_left_alone(self):
        self.run_case("live_host_is_left_alone")

    def test_half_configured_host_replugs(self):
        self.run_case("half_configured_host_replugs")

    def test_superspeed_is_asked_for(self):
        self.run_case("superspeed_is_asked_for")

    def test_superspeed_offers_packets(self):
        self.run_case("superspeed_offers_packets")

    def test_first_setup_survives_the_cache(self):
        self.run_case("first_setup_survives_the_cache")

    def test_superspeed_link_state_is_alive(self):
        self.run_case("superspeed_link_state_is_alive")

    def test_superspeed_packet_sizes(self):
        self.run_case("superspeed_packet_sizes")

    def test_superspeed_falls_back(self):
        self.run_case("superspeed_falls_back")

    def test_proven_superspeed_is_tried_again(self):
        self.run_case("proven_superspeed_is_tried_again")

    def test_control_in_transfer(self):
        self.run_case("control_in_transfer")

    def test_control_in_zlp(self):
        self.run_case("control_in_zlp")

    def test_activate_ends_running_transfer(self):
        self.run_case("activate_ends_running_transfer")

    def test_bulk_in_zlp_pair(self):
        self.run_case("bulk_in_zlp_pair")

    def test_control_out_data_stage(self):
        self.run_case("control_out_data_stage")

    def test_trbs_do_not_share_cache_lines(self):
        self.run_case("trbs_do_not_share_cache_lines")

    def test_resource_survives_other_commands(self):
        self.run_case("resource_survives_other_commands")

    def test_end_transfer_is_waited_for(self):
        self.run_case("end_transfer_is_waited_for")

    def test_activity_counts_queue_and_events(self):
        """the activity marker the adaptive poll watches: accepted starts and event passes, nothing else."""
        self.run_case("activity_counts_queue_and_events")

    def test_poll_delay_policy(self):
        """fast poll while activity is recent (2 ms window), the usual 1 ms otherwise."""
        self.run_case("poll_delay_policy")

    def test_fifo_plan_of_the_board(self):
        self.run_case("fifo_plan_of_the_board")

    def test_fifo_plan_limits(self):
        self.run_case("fifo_plan_limits")

    def test_fifo_bulk_in_gets_16_packets(self):
        self.run_case("fifo_bulk_in_gets_16_packets")

    def test_fifo_survives_speed_changes(self):
        self.run_case("fifo_survives_speed_changes")

    def test_fifo_left_alone_at_high_speed(self):
        self.run_case("fifo_left_alone_at_high_speed")

    def test_fifo_second_bulk_in(self):
        self.run_case("fifo_second_bulk_in")

    def test_fifo_not_moved_under_a_transfer(self):
        self.run_case("fifo_not_moved_under_a_transfer")

    def test_fifo_small_and_single_port_ram(self):
        self.run_case("fifo_small_and_single_port_ram")


class TestDwc3Proto(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.exe = build_driver(cls)

    def run_case(self, name):
        result = subprocess.run([self.exe, name], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_trb_setup(self):
        self.run_case("trb_setup")

    def test_phys_ep(self):
        self.run_case("phys_ep")

    def test_decode_events(self):
        self.run_case("decode_events")

    def test_depcfg_bulk_in(self):
        self.run_case("depcfg_bulk_in")

    def test_start_and_end_transfer(self):
        self.run_case("start_and_end_transfer")

    def test_ep0_plan(self):
        self.run_case("ep0_plan")

    def test_zlp_needed(self):
        self.run_case("zlp_needed")


class TestUsbMac(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.exe = build_driver(cls)

    def test_mac_is_stable_and_local(self):
        result = subprocess.run([self.exe, "mac"], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)


IO = "__ZN21IOUSBDeviceController2ioEiP18IOMemoryDescriptoryP21IOUSBDeviceCompletionPyj"
SETUP = ("__ZN30AppleVirtIOUSBDeviceController18handleSetupRequestEN7libkern17bounded_array_ref"
         "IKhN9os_detail21panic_trapping_policyEEE")
STATE_CHANGE = ("__ZN30AppleVirtIOUSBDeviceController31handleControlRequestStateChangeEN25IOUSBDeviceControlRequest"
                "20tControlRequestStateES1_")

# (constant in usbdev_abi.hpp, value, function, byte offset, instruction word that encodes the value there)
ABI_EVIDENCE = [
    ("kReqEndpoint", 0, IO, 0xb8, 0xb9000019),  # str w25, [x0]: endpoint address
    ("kReqBuffer", 8, IO, 0xbc, 0xf9000418),  # str x24, [x0, #8]: IOMemoryDescriptor
    ("kReqStatus", 40, "__ZN21IOUSBDeviceController18completeEndpointIOEP24_IOUSBDeviceIORequestTag",
     0x64, 0xb9402a62),  # ldr w2, [x19, #40]
    ("kReqTimeoutMs", 44, IO, 0xe4, 0xb9002eb6),  # str w22, [x21, #44]
    ("kReqLength", 64, IO, 0xdc, 0xf90022b7),  # str x23, [x21, #64]
    ("kReqActual", 72, "__ZN30AppleVirtIOUSBDeviceController20startNonIsocEndpointEi",
     0xf8, 0xf9002708),  # str x8, [x24, #72]
    ("kReqCompletion", 80, IO, 0xf4, 0x3d8016a0),  # str q0, [x21, #80]
    ("kCtrlControlRequest", 488, SETUP, 0x74, 0xf940f660),  # ldr x0, [x19, #488]
    ("kCrState", 12, SETUP, 0x78, 0xb9400c08),  # ldr w8, [x0, #12]
    ("kCrStateIdle", 1, "__ZN25IOUSBDeviceControlRequest26statusStageWriteCompletionEPvij",
     0x50, 0x52800028),  # mov w8, #1
    ("kCrStateOutData", 5, "__ZN25IOUSBDeviceControlRequest21receiveControlOutDataEyPK28IOUSBDeviceControl"
     "CompletionP18IOMemoryDescriptor", 0x188, 0x528000a8),  # mov w8, #5
    ("kCrStateInDataDone", 8, "__ZN25IOUSBDeviceControlRequest24dataStageWriteCompletionEPvij",
     0x1e4, 0x52800108),  # mov w8, #8
    ("kCrStateInData", 3, STATE_CHANGE, 0x70, 0x71000ebf),  # cmp w21, #3 (old state)
    ("kCrStateInDataDone", 8, STATE_CHANGE, 0x78, 0x7100229f),  # cmp w20, #8 (new state)
    ("kSpeedHigh", 2, "__ZN30AppleVirtIOUSBDeviceController18getConnectionSpeedEv", 0x4, 0x52800040),
    ("kSpeedSuper", 3, "__ZN21IOUSBDeviceController23handleUSBConnectionDoneEv",
     0x108, 0x71000ebf),  # cmp w21, #3 before bcdUSB 0x320
    ("kNcmPropertySearch", 3, "__ZN24AppleUSBDeviceNCMControl5startEP9IOService",
     0x220, 0x52800063),  # mov w3, #3: getProperty(.., recursive | parents)
]

ABI_STRINGS = [
    ("kDeviceMacKey", "device-mac-address"),
    ("kHostMacKey", "host-mac-address"),
    ("kDeviceDescriptionKey", "DeviceDescription"),
    ("kConfigurationDescriptorsKey", "ConfigurationDescriptors"),
    ("kInterfacesKey", "Interfaces"),
    ("kNcmControlFunction", "AppleUSBNCMControl"),
    ("kNcmDataFunction", "AppleUSBNCMData"),
]


def abi_header():
    text = (KEXT / "usbdev_abi.hpp").read_text()
    nums = {m.group(1): int(m.group(2), 0)
            for m in re.finditer(r"inline constexpr \w+ (k\w+) =\s*(0x[0-9a-fA-F]+|\d+)u?;", text)}
    strs = dict(re.findall(r'inline constexpr char (k\w+)\[\] = "([^"]*)";', text))
    return nums, strs


class TestUsbDevAbi(unittest.TestCase):
    """Recovered IOUSBDeviceController contract: header values against the code they were read from."""

    def test_header_matches_evidence(self):
        nums, strs = abi_header()
        for name, value, *_ in ABI_EVIDENCE:
            self.assertEqual(nums.get(name), value, name)
        for name, value in ABI_STRINGS:
            self.assertEqual(strs.get(name), value, name)

    def test_offsets_match_kernelcache_code(self):
        kc = os.environ.get("MALUM_KC_REF")
        if not kc:
            self.skipTest("MALUM_KC_REF names no kernelcache")
        import gen_vma2_kpi
        syms, _ = gen_vma2_kpi.load_symbols(Path(kc))
        raw = Path(kc).read_bytes()
        for name, _value, func, off, word in ABI_EVIDENCE:
            at = syms[func] + off - gen_vma2_kpi.VIRT_BASE
            self.assertEqual(struct.unpack_from("<I", raw, at)[0], word, name)
        for name, value in ABI_STRINGS:
            self.assertIn(b"\0" + value.encode() + b"\0", raw, name)


if __name__ == "__main__":
    unittest.main()
