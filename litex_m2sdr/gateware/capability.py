#
# This file is part of LiteX-M2SDR.
#
# Copyright (c) 2024-2026 Enjoy-Digital <enjoy-digital.fr>
# SPDX-License-Identifier: BSD-2-Clause

from litex.gen import *

from litex.soc.interconnect.csr import *

# Gateware Version ---------------------------------------------------------------------------------

# Distributed Spectrum gateware release, readable at runtime (ds gateware_version; libm2sdr
# m2sdr_get_gateware_version()). Every change that ships bumps the patch number only; major.minor
# stay put. Images built before this register existed read 0 there.
GATEWARE_VERSION = "1.1.3"

def gateware_version_word(version_str):
    """major.minor.patch -> (major << 16) | (minor << 8) | patch (compares as an integer)."""
    major, minor, patch = map(int, version_str.split("."))
    assert 0 <= major < 2**16 and 0 <= minor < 2**8 and 0 <= patch < 2**8
    return (major << 16) | (minor << 8) | patch

# Capability ---------------------------------------------------------------------------------------

class Capability(LiteXModule):
    """Expose build-time feature and configuration CSRs to software."""
    def __init__(self, api_version_str,
        # PCIe.
        pcie_enabled, pcie_speed, pcie_lanes, pcie_ptm,
        # Ethernet.
        eth_enabled, eth_speed, eth_ptp, eth_ptp_rfic_clock,
        # SATA.
        sata_enabled, sata_gen, sata_mode,
        # GPIO.
        gpio_enabled,
        # White Rabbit.
        wr_enabled,
        # Timed TX.
        timed_tx,
        # Board.
        variant, jtagbone, eth_sfp, wr_sfp,
        # RFIC.
        rfic_oversampling=0,
        # RX gain tag.
        rx_gain_tag=0,
        # GPS time input.
        gps=0,
        # M.2 breakout GPIO / VITA 49.2 RX framing.
        m2_gpio=0,
        rx_vrt=0):

        # API Version.
        # ------------
        major, minor   = map(int, api_version_str.split('.'))
        api_version    = (major << 16) | minor
        self._api_version = CSRStatus(32,
            description = "API Version of the gateware (e.g., 0x0100 for v1.0).",
            reset       = api_version
        )
        # Features.
        # ---------
        self._features = CSRStatus(32, fields=[
            CSRField("pcie",     size=1, offset=0, reset=int(pcie_enabled), description="PCIe     is present."),
            CSRField("eth",      size=1, offset=1, reset=int(eth_enabled),  description="Ethernet is present."),
            CSRField("sata",     size=1, offset=2, reset=int(sata_enabled), description="SATA     is present."),
            CSRField("gpio",     size=1, offset=3, reset=int(gpio_enabled), description="GPIO     is present."),
            CSRField("wr",       size=1, offset=4, reset=int(wr_enabled),   description="White Rabbit is present."),
            CSRField("jtagbone", size=1, offset=5, reset=int(jtagbone),     description="JTAGBone is present."),
            CSRField("eth_ptp",  size=1, offset=6, reset=int(eth_ptp),      description="Ethernet PTP time discipline is present."),
            CSRField("eth_ptp_rfic_clock", size=1, offset=7, reset=int(eth_ptp_rfic_clock),
                description="Ethernet PTP can discipline the RFIC reference clock path."),
            CSRField("timed_tx", size=1, offset=8, reset=int(timed_tx),
                description="Hardware timed-TX gate (and its timestamp-offset CSRs) is present."),
            CSRField("rfic_oversampling", size=1, offset=9, reset=int(rfic_oversampling),
                description="RFIC oversampling datapath (128-bit, 491.52 MHz, 2T2R@122.88) is present."),
            # Bits 10-23 are left to upstream LiteX-M2SDR. Distributed Spectrum features: 24-31.
            CSRField("rx_gain_tag", size=1, offset=24, reset=int(rx_gain_tag),
                description="RX header gain tag (AD9361 CTRL_OUT gain index per frame, DS rx_gain_tag CSRs) is present."),
            CSRField("gps", size=1, offset=25, reset=int(gps),
                description="GPS time input (UBX-NAV-TIMEUTC UART + qualified PPS -> board time sync, GPS CSRs) is present."),
            CSRField("m2_gpio", size=1, offset=26, reset=int(m2_gpio),
                description="M.2 breakout GPIO (PPS_IN, PPS_OUT, Synchro_GPIO1-5 as host tristate GPIO, M2_GPIO CSRs) is present."),
            CSRField("rx_vrt", size=1, offset=27, reset=int(rx_vrt),
                description="VITA 49.2 RX framing with GPS UTC TSI/TSF (VRT_RX CSRs) is present."),
            # Reserved bits for future features.
        ], description="Hardware feature presence bitfield.")

        # PCIe Config.
        # ------------
        pcie_speed_map  = {"gen1": 0, "gen2": 1}
        pcie_lanes_map  = {1: 0, 2: 1, 4: 2}
        pcie_speed_value = pcie_speed_map[pcie_speed] if pcie_enabled else 0
        pcie_lanes_value = pcie_lanes_map[pcie_lanes] if pcie_enabled else 0
        self._pcie_config = CSRStatus(32, fields=[
            CSRField("speed", size=2, offset=0, reset=pcie_speed_value, values=[
                ("``0b00``", "Gen1"),
                ("``0b01``", "Gen2"),
            ], description="PCIe speed configuration."),
            CSRField("lanes", size=2, offset=2, reset=pcie_lanes_value, values=[
                ("``0b00``", "X1"),
                ("``0b01``", "X2"),
                ("``0b10``", "X4"),
                ("``0b11``", "Reserved"),
            ], description="PCIe lanes configuration."),
            CSRField("ptm", size=1, offset=4, reset=pcie_ptm, values=[
                ("``0``", "PTM disabled or not present."),
                ("``1``", "PTM enabled."),
            ], description="PCIe Precision Time Measurement (PTM) enable status."),
            # Reserved bits.
        ], description="PCIe configuration. Valid only if features.pcie is set.")

        # Ethernet Config.
        # ----------------
        eth_speed_map  = {"1000basex": 0, "2500basex": 1, "5000baser": 2}
        eth_speed_value = eth_speed_map[eth_speed] if eth_enabled else 0
        self._eth_config = CSRStatus(32, fields=[
            CSRField("speed", size=2, offset=0, reset=eth_speed_value, values=[
                ("``0b00``", "1Gbps"),
                ("``0b01``", "2.5Gbps"),
                ("``0b10``", "5Gbps"),
                ("``0b11``", "Reserved"),
            ], description="Ethernet speed configuration."),
            CSRField("ptp", size=1, offset=2, reset=int(eth_ptp), description="Ethernet PTP time discipline build support."),
            CSRField("ptp_rfic_clock", size=1, offset=3, reset=int(eth_ptp_rfic_clock),
                description="PTP-to-RFIC-reference clock discipline build support."),
            # Reserved bits.
        ], description="Ethernet configuration. Valid only if features.eth is set.")

        # SATA Config.
        # ------------
        sata_gen_map  = {
            "gen1": 0,
            "gen2": 1,
            "gen3": 2,
        }
        sata_mode_map = {
            "read-only":  0,
            "write-only": 1,
            "read+write": 2,
        }
        sata_gen_value  = sata_gen_map[sata_gen] if sata_enabled else 0
        sata_mode_value = sata_mode_map[sata_mode] if sata_enabled else 0
        self._sata_config = CSRStatus(32, fields=[
            CSRField("gen", size=2, offset=0, reset=sata_gen_value, values=[
                ("``0b00``", "Gen1"),
                ("``0b01``", "Gen2"),
                ("``0b10``", "Gen3"),
                ("``0b11``", "Reserved"),
            ], description="SATA generation configuration."),
            CSRField("mode", size=2, offset=2, reset=sata_mode_value, values=[
                ("``0b00``", "Read-only"),
                ("``0b01``", "Write-only"),
                ("``0b10``", "Read+Write"),
                ("``0b11``", "Reserved"),
            ], description="SATA mode configuration."),
            # Reserved bits.
        ], description="SATA configuration. Valid only if features.sata is set.")

        # Board Info.
        # -----------
        variant_map   = {"m2": 0, "baseboard": 1}
        variant_value = variant_map.get(variant, 0)
        self._board_info = CSRStatus(32, fields=[
            CSRField("variant",  size=2, offset=0, reset=variant_value, values=[
                ("``0b00``", "M.2"),
                ("``0b01``", "Baseboard"),
                ("``0b10``", "Reserved"),
                ("``0b11``", "Reserved"),
            ], description="Board variant."),
            CSRField("jtagbone", size=1, offset=2, reset=int(jtagbone), description="JTAGBone enabled."),
            CSRField("eth_sfp",  size=1, offset=3, reset=int(eth_sfp),  description="Ethernet SFP index."),
            CSRField("wr_sfp",   size=1, offset=4, reset=int(wr_sfp),   description="White Rabbit SFP index."),
            # Reserved bits.
        ], description="Board-level configuration.")

# DS Registers -------------------------------------------------------------------------------------

class DSRegisters(LiteXModule):
    """Distributed Spectrum registers, in a CSR location of their own.

    They used to be appended to the capability and header blocks, at addresses upstream LiteX-M2SDR
    then gave to other registers (flash image size, board, chains, TX gating). Nothing of ours is
    appended to an upstream block any more: see the CSR locations 46-49 in litex_m2sdr.py.
    Append only: the addresses of the existing registers do not move. Images without the block read
    0 here, which software takes as "unversioned".

    header_rx: RX header inserter with a gain tag (None: the gain tag registers read 0).
    """
    def __init__(self, header_rx=None,
        gateware_version_str = GATEWARE_VERSION,
        git_hash             = 0,
        git_dirty            = False,
        build_time           = 0):

        # Gateware Version / Build Info.
        # ------------------------------
        self._gateware_version = CSRStatus(32, fields=[
            CSRField("patch", size=8,  offset=0,  reset=gateware_version_word(gateware_version_str) & 0xff,
                description="Patch number: bumped for every change."),
            CSRField("minor", size=8,  offset=8,  reset=(gateware_version_word(gateware_version_str) >> 8) & 0xff,
                description="Minor number."),
            CSRField("major", size=16, offset=16, reset=gateware_version_word(gateware_version_str) >> 16,
                description="Major number."),
        ], description=f"Gateware release (v{gateware_version_str}): (major << 16) | (minor << 8) | patch.")
        self._git_hash = CSRStatus(32, reset=git_hash & 0xffffffff,
            description="First 8 hex digits of the litex_m2sdr commit the gateware was built from (0: unknown).")
        self._build_info = CSRStatus(32, fields=[
            CSRField("git_dirty", size=1, offset=0, reset=int(bool(git_dirty)),
                description="The tree had uncommitted changes when the gateware was built."),
        ], description="Build flags.")
        self._build_time = CSRStatus(32, reset=build_time & 0xffffffff,
            description="Build time, UTC seconds since 1970 (0: unknown).")

        # RX Gain Tag.
        # ------------
        self._rx_gain_tag = CSRStorage(fields=[
            CSRField("enable", size=1, offset=0, reset=0, values=[
                ("``0b0``", "RX header word is the legacy sync word."),
                ("``0b1``", "RX header word is the RX gain tag (needs header_enable)."),
            ]),
        ], description="RX gain tag control. Change only while the RX DMA is stopped.")
        self._rx_gain_tag_status = CSRStatus(fields=[
            CSRField("active", size=1, offset=0,
                description="The gain-tag path is in use (enable, header_enable and a frame that fits the frame FIFO)."),
            CSRField("fifo_depth", size=16, offset=16, reset=0 if header_rx is None else header_rx.framer.fifo_depth,
                description="Frame FIFO depth in words: the longest frame that can be tagged."),
        ])
        if header_rx is not None:
            self.comb += [
                header_rx.gain_tag_enable.eq(self._rx_gain_tag.fields.enable),
                self._rx_gain_tag_status.fields.active.eq(header_rx.gain_tag_active),
            ]
