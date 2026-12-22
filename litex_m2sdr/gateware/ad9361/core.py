#
# This file is part of LiteX-M2SDR.
#
# Copyright (c) 2024-2026 Enjoy-Digital <enjoy-digital.fr>
# SPDX-License-Identifier: BSD-2-Clause

from migen import *
from migen.genlib.cdc import MultiReg, PulseSynchronizer

from litex.gen import *

from litex.soc.interconnect     import stream
from litex.soc.interconnect.csr import *

from litepcie.common import *

from litex_m2sdr.gateware.gpio import GPIORXPacker, GPIOTXUnpacker

from litex_m2sdr.gateware.cdc import ClockDomainCrossingRegistered

from litex_m2sdr.gateware.ad9361.phy              import AD9361PHY
from litex_m2sdr.gateware.ad9361.phy_oversampling import AD9361OversamplingPHY
from litex_m2sdr.gateware.ad9361.spi     import AD9361SPIMaster
from litex_m2sdr.gateware.ad9361.bitmode import AD9361TXBitMode, AD9361RXBitMode
from litex_m2sdr.gateware.ad9361.bitmode import RX_TIMESTAMP_WIDTH, RX_GAIN_WIDTH, rx_layout
from litex_m2sdr.gateware.ad9361.bitmode import _sign_extend
from litex_m2sdr.gateware.ad9361.prbs    import AD9361PRBSGenerator, AD9361PRBSChecker
from litex_m2sdr.gateware.ad9361.prbs    import AD9361PRBS1R1TGenerator, AD9361PRBS1R1TChecker
from litex_m2sdr.gateware.ad9361.agc     import (
    AGC_DEFAULT_HIGH_THRESHOLD,
    AGC_DEFAULT_LOW_THRESHOLD,
    AGCSaturationCount,
)

# AD9361 CTRL_OUT Sampler --------------------------------------------------------------------------

class AD9361CtrlOutSampler(LiteXModule):
    """Sample the AD9361 CTRL_OUT[7:0] pins into clock domain ``cd`` as an RX gain side field.

    The pins change asynchronously to every FPGA clock. Each bit goes through its own two-flop
    synchronizer, so a multi-bit change can land torn (bits from both values) for one cycle. The
    settle guard only accepts a byte seen identical on two consecutive cycles, which rejects those
    torn bytes (the same guard as bladeRF_DS ctrl_out_xfer.vhd). ``gain`` is the RX_GAIN_WIDTH side
    field: [7:0] the last settled byte, [8] set once a first byte has settled.

    With the AD9361 CTRL_OUT pointer (register 0x035) at 0x16, the byte is [6:0] the RX1 full
    gain-table index and [7] the RX1 gain-lock flag (UG-570 Table 44).
    """
    def __init__(self, ctrl_out, cd="sys"):
        assert len(ctrl_out) == 8
        self.gain = Signal(RX_GAIN_WIDTH)

        # # #

        synced  = Signal(8)
        prev    = Signal(8)
        settled = Signal(8)
        valid   = Signal()
        self.specials += MultiReg(ctrl_out, synced, odomain=cd)
        sync = getattr(self.sync, cd)
        sync += [
            prev.eq(synced),
            If(synced == prev,
                settled.eq(synced),
                valid.eq(1),
            ),
        ]
        self.comb += self.gain.eq(Cat(settled, valid))

# Architecture -------------------------------------------------------------------------------------
#
# The AD9361 PHY has the following simplified architecture:
#                                                                 ┌───────────────────┐
#                                                                 │                   │
#                                                                 │     SPI Core      ├──► SPI
#                                                                 │                   │
#                                                                 └───────────────────┘
#                               ┌────────────┐  ┌───┐
#                               │            │  │   │      ┌──────────────────────────┐
#                               │  RX PRBS   ◄──┤   │      │                          │
#                               │            │  │ D │      │          ┌───────────┐   │
#                               └────────────┘  │ E │      │          │  RX Data  │   │
#                                               │ M ◄──────┼──────────┤    2:1    ◄───┼── RX Data
#                ┌──────┐  ┌──────┐   ┌──────┐  │ U │      │          │    DDR    │   │
#     Source     │      │  │12-bit│   │      │  │ X │      │          └───────────┘   │
#    (To DMA) ◄──┤ BUF  ◄──┤ 8-bit◄───┤ CDC  ◄──┤   ◄─┐    │                    X6    │
#                │      │  │ mode │   │      │  │   │ │    │                          │  From AD9361
#                └──────┘  └──────┘   └──────┘  └───┘ │    │                          │
#                                                     │    │          ┌───────────┐   │
#                                                     │    │          │  RX Clk   │   │
#                                                     │    │      ┌───┤    BUF    ◄───┼── RX Clk
#                                                    T│    │      │   │           │   │
#                                                    X│    │      │   └───────────┘   │
#                                                    -│    │      │                   │
#                                                    R│    │      │                   │
#                                                    X│    │      │RFIC Clk           │
#                                                    -│    │      │                   │
#                                                    L│    │      │                   │
#                                                    o│    │      │                   │
#                                                    o│    │      │   ┌───────────┐   │
#                                                    p│    │      │   │  TX Clk   │   │
#                                                    b│    │      └───►    2:1    ├───┼─► TX Clk
#                                                    a│    │          │    DDR    │   │
#                                                    c│    │          └───────────┘   │
#                                                    k│    │                          │
#                              ┌────────────┐  ┌───┐  │    │                          │
#                              │            │  │   │  │    │                          │  To AD9361
#                              │  TX PRBS   ├──►   │  │    │                          │
#                              │            │  │   │  │    │          ┌───────────┐   │
#                              └────────────┘  │ M │  │    │          │  TX Data  │   │
#                                              │ U ├──┴────┼──────────►    2:1    ├───┼─► TX Data
#                ┌──────┐  ┌──────┐  ┌──────┐  │ X │       │          │    DDR    │   │
#    Sink        │      │  │12-bit│  │      │  │   │       │          └───────────┘   │
#   (From DMA) ──►  BUF ├──► 8-bit├──► CDC  ├──►   │       │                    X6    │
#                │      │  │ mode │  │      │  │   │       │                          │
#                └──────┘  └──────┘  └──────┘  └───┘       │            PHY           │
#                                                          └──────────────────────────┘
# - The rfic_clk is recovered from the AD9361 RX Clk through a Clk buffer.
# - The rfic_clk is used for both TX/RX.
# - 2:1 Serialization/Deserialiation is used on TX/RX.
# - RX sampling (on the FPGA) is adjusted through AD9361 registers.
# - TX sampling (on the AD931) is adjusted through AD9361 registers.
# - An optional TX-RX loopback is implemented.
# - Sink/Source stream operate in sys_clk domain @ 64-bit and are converted to/from rfic_clk.

# AD9361 RFIC --------------------------------------------------------------------------------------

class AD9361RFICStreamBypass(LiteXModule):
    def __init__(self, data_width=64, layout=None):
        layout = dma_layout(data_width) if layout is None else layout
        self.sink   = stream.Endpoint(layout)
        self.source = stream.Endpoint(layout)

        # # #

        self.comb += self.sink.connect(self.source)


class AD9361RFIC(LiteXModule):
    def __init__(self, rfic_pads, spi_pads, sys_clk_freq,
        with_tx_fifo = False, tx_fifo_depth = 8192,
        with_rx_fifo = False, rx_fifo_depth = 8192, rx_fifo_timestamp_width = 32,
        oversampling = False,
        with_rx_timestamp = False,
        with_rx_gain = False):
        # oversampling=True selects the 2T2R @ 122.88 MSPS PHY (phy_oversampling.py: OSERDESE2 TX,
        # per-lane RX deskew, no internal loopback) and runs the DMA-facing datapath (sink/source,
        # buffers, bitmode, CDC) at 128-bit = two (ia,qa,ib,qb) groups per word, halving the
        # sys-domain word rate so 2T2R @ 122.88 MSPS fits the 64-bit @ 125MHz fabric. The PHY
        # serializer stays 64-bit (one group); a 128->64 scatter (TX) and 64->128 gather (RX) sit
        # at the PHY boundary in the rfic domain (which has 4x headroom at 491.52MHz). The default
        # keeps the standard PHY (phy.py) and the 64-bit datapath unchanged.
        self.oversampling = oversampling
        dw = 128 if oversampling else 64
        # with_rx_timestamp=True adds a "timestamp" field to the RX stream: a free-running count
        # of rfic_clk cycles (245.76 MHz at 122.88 MSPS 1T1R / 61.44 MSPS 2T2R), written into the
        # RX RFIC FIFO along with each valid sample word and carried across to source. Not
        # supported with oversampling: a 64-bit counter does not close timing at 491.52 MHz.
        assert not (with_rx_timestamp and oversampling), "RX timestamps require oversampling=False."
        self.with_rx_timestamp = with_rx_timestamp
        # with_rx_gain=True adds a "gain" field to the RX stream: the AD9361 CTRL_OUT byte (RX1
        # gain index + lock with CTRL_OUT pointer 0x16) sampled in the rfic domain and written into
        # the RX RFIC FIFO with each valid sample word, so it stays aligned with its samples
        # through the FIFO, CDC and bitmode (see AD9361CtrlOutSampler and the RX header gain tag).
        # Not supported with oversampling (the 64->128 gather and the registered CDC carry data
        # only).
        assert not (with_rx_gain and oversampling), "RX gain tags require oversampling=False."
        self.with_rx_gain = with_rx_gain
        rx_dw_layout = rx_layout(dw, with_rx_timestamp, with_rx_gain)
        # Stream Endpoints -------------------------------------------------------------------------
        self.sink   = stream.Endpoint(dma_layout(dw))
        self.source = stream.Endpoint(rx_dw_layout)

        # Config/Control/Status registers ----------------------------------------------------------
        self._config = CSRStorage(fields=[
            CSRField("rst_n",  size=1, offset=0, values=[
                ("``0b0``", "Reset the AD9361."),
                ("``0b1``", "Enable the AD9361."),
            ]),
            CSRField("enable", size=1, offset=1, values=[
                ("``0b0``", "AD9361 disabled."),
                ("``0b1``", "AD9361 enabled."),
            ]),
            CSRField("txnrx",  size=1, offset=4, values=[
                ("``0b0``", "Set to TX mode."),
                ("``0b1``", "Set to RX mode."),
            ]),
            CSRField("en_agc", size=1, offset=5, values=[
                ("``0b0``", "Disable AGC."),
                ("``0b1``", "Enable AGC."),
            ]),
        ])
        self._ctrl = CSRStorage(fields=[
            CSRField("ctrl", size=4, offset=0, values=[
                ("``0b0000``", "All control pins low."),
                ("``0b1111``", "All control pins high."),
            ], description="AD9361's control pins.")
        ])
        self._stat = CSRStatus(fields=[
            CSRField("stat", size=8, offset=0, values=[
                ("``0b00000000``", "All status pins low."),
                ("``0b11111111``", "All status pins high."),
            ], description="AD9361's status pins.")
        ])
        self._bitmode = CSRStorage(fields=[
            CSRField("mode", size=2, offset=0, values=[
                ("``0b00``", "12-bit mode in SC16/Q11 transport containers."),
                ("``0b01``", " 8-bit mode in SC8/Q7 transport containers."),
                ("``0b10``", "BFP8 block-floating transport mode."),
            ], description="Sample format.")
        ])

        # # #

        # Clocking ---------------------------------------------------------------------------------
        self.cd_rfic = ClockDomain("rfic")

        # SPI --------------------------------------------------------------------------------------
        self.spi = AD9361SPIMaster(spi_pads, data_width=24, clk_divider=8)

        # Config / Status --------------------------------------------------------------------------
        self.sync += [
            # AD9361 Control.
            rfic_pads.rst_n.eq(self._config.fields.rst_n),
            rfic_pads.enable.eq(self._config.fields.enable),
            rfic_pads.txnrx.eq(self._config.fields.txnrx),
            rfic_pads.en_agc.eq(self._config.fields.en_agc),

            # AD9361 Control/Status IOs.
            rfic_pads.ctrl.eq(self._ctrl.storage),
            self._stat.fields.stat.eq(rfic_pads.stat),
        ]

        # PHY --------------------------------------------------------------------------------------
        # Standard PHY (phy.py) for all rates up to 61.44 MSPS 2T2R / 122.88 MSPS 1T1R; the
        # oversampling PHY (phy_oversampling.py) for 2T2R @ 122.88 MSPS (491.52 MHz DATA_CLK).
        if oversampling:
            self.phy = AD9361OversamplingPHY(rfic_pads)
        else:
            self.phy = AD9361PHY(rfic_pads)
        # rfic clock for MultiClkMeasurement: the oversampling PHY provides a /4 divided
        # (clock, increment) pair since a free-running 64-bit counter does not close timing at
        # 491.52 MHz; the standard PHY's rfic clock is counted directly.
        self.rfic_meas_clk = getattr(self.phy, "meas_clk", ClockSignal("rfic"))

        # TX/RX UnPacker/Packer (GPIOs) ------------------------------------------------------------

        self.gpio_tx_unpacker = gpio_tx_unpacker = GPIOTXUnpacker()
        self.gpio_rx_packer   = gpio_rx_packer   = GPIORXPacker()

        # Cross domain crossing --------------------------------------------------------------------
        if oversampling:
            # Registered-flags CDC FIFOs: keep the pointer synchronizers out of the memory port
            # address/enable cones so the rfic side closes timing at 491.52MHz (see gateware/cdc.py).
            self.tx_cdc = tx_cdc = ClockDomainCrossingRegistered(
                layout  = dma_layout(dw),
                cd_from = "sys",
                cd_to   = "rfic",
                # Read in the rfic domain at 491.52MHz: registered_read selects the 128-bit mux
                # with the REGISTERED read pointer (reg -> mux -> reg) so the read closes
                # single-cycle at this rate; the one-cycle bubble it introduces is harmless since
                # the scatter pulls only ~1-in-8. register_storage uses an FF array (LUTRAM's
                # write clock would violate the RAMD32 min low-pulse-width at 491.52MHz).
                register_storage = True,
                registered_read  = True,
            )
            self.rx_cdc = rx_cdc = ClockDomainCrossingRegistered(
                layout  = dma_layout(dw),
                cd_from = "rfic",
                cd_to   = "sys",
                # rfic_clk-clocked LUTRAM writes violate the RAMD32 min low-pulse-width at 491.52MHz.
                register_storage = True,
            )
        else:
            self.tx_cdc = tx_cdc = stream.ClockDomainCrossing(
                layout  = dma_layout(dw),
                cd_from = "sys",
                cd_to   = "rfic",
                with_common_rst = True
            )
            self.rx_cdc = rx_cdc = stream.ClockDomainCrossing(
                layout  = rx_dw_layout,
                cd_from = "rfic",
                cd_to   = "sys",
                with_common_rst = True
            )

        # Buffers (For Timings) --------------------------------------------------------------------
        self.tx_buffer = tx_buffer = stream.Buffer(dma_layout(dw))
        self.rx_buffer = rx_buffer = stream.Buffer(rx_dw_layout)
        self.tx_rfic_fifo_started = tx_rfic_fifo_started = Signal()
        if with_tx_fifo:
            self.tx_rfic_fifo = tx_rfic_fifo = ClockDomainsRenamer("rfic")(
                stream.SyncFIFO(dma_layout(dw), depth=tx_fifo_depth, buffered=True)
            )
            tx_fifo_start_level = max(1, tx_fifo_depth//2)
            tx_rfic_fifo_primed = Signal()
            self.comb += tx_rfic_fifo_primed.eq(tx_rfic_fifo.level >= tx_fifo_start_level)
            self.sync.rfic += [
                If(tx_rfic_fifo_primed,
                    tx_rfic_fifo_started.eq(1)
                ).Elif(tx_rfic_fifo.level == 0,
                    tx_rfic_fifo_started.eq(0)
                )
            ]
        else:
            self.tx_rfic_fifo = tx_rfic_fifo = AD9361RFICStreamBypass(dw)
            self.comb += tx_rfic_fifo_started.eq(1)

        # With the RX timestamp, the deep FIFO stores only the low rx_fifo_timestamp_width bits of
        # each word's stamp (rebuilt to RX_TIMESTAMP_WIDTH at its output, see below): 64 bits per
        # word would cost 8192x139 = 35 BRAMs, and that congests the rfic_clk region.
        if with_rx_timestamp:
            self.rx_timestamp = Signal(RX_TIMESTAMP_WIDTH) # rfic_clk cycle counter (driven below).
        narrow_stamp = with_rx_fifo and with_rx_timestamp and rx_fifo_timestamp_width < RX_TIMESTAMP_WIDTH
        rx_fifo_layout = rx_dw_layout
        if narrow_stamp:
            rx_fifo_layout = stream.EndpointDescription([(name, rx_fifo_timestamp_width) if name == "timestamp"
                else (name, width) for name, width in rx_dw_layout.payload_layout])
        if with_rx_fifo:
            self.rx_rfic_fifo = rx_rfic_fifo = ClockDomainsRenamer("rfic")(
                stream.SyncFIFO(rx_fifo_layout, depth=rx_fifo_depth, buffered=True)
            )
        else:
            self.rx_rfic_fifo = rx_rfic_fifo = AD9361RFICStreamBypass(dw, layout=rx_dw_layout)

        # BitMode ----------------------------------------------------------------------------------
        self.tx_bitmode = tx_bitmode = AD9361TXBitMode(data_width=dw)
        self.rx_bitmode = rx_bitmode = ResetInserter()(AD9361RXBitMode(data_width=dw,
            with_timestamp = with_rx_timestamp,
            with_gain      = with_rx_gain,
        ))
        self.comb += tx_bitmode.mode.eq(self._bitmode.fields.mode)
        self.comb += rx_bitmode.mode.eq(self._bitmode.fields.mode)

        # Data Flow --------------------------------------------------------------------------------

        # TX.
        # ---
        # Sink -> TX Buffer -> TX BitMode -> TX CDC -> optional TX RFIC FIFO -> [oversampling:
        # 128->64 scatter] -> GPIOTXUnpacker -> PHY. The PHY serializer is always 64-bit (one
        # group); with oversampling the scatter splits each 128-bit (two-group) word into two
        # 64-bit words in the rfic domain (which has 4x headroom at 491.52MHz).
        tx_stages = [self.sink, tx_buffer, tx_bitmode, tx_cdc, tx_rfic_fifo]
        if oversampling:
            self.tx_scatter = tx_scatter = ClockDomainsRenamer("rfic")(stream.Converter(128, 64))
            tx_stages.append(tx_scatter)
        tx_stages.append(gpio_tx_unpacker)
        self.tx_pipeline = stream.Pipeline(*tx_stages)
        self.comb += [
            self.phy.sink.valid.eq(gpio_tx_unpacker.source.valid & tx_rfic_fifo_started),
            gpio_tx_unpacker.source.ready.eq(self.phy.sink.ready & tx_rfic_fifo_started),
            self.phy.sink.ia.eq(gpio_tx_unpacker.source.data[0*16:1*16]),
            self.phy.sink.qa.eq(gpio_tx_unpacker.source.data[1*16:2*16]),
            self.phy.sink.ib.eq(gpio_tx_unpacker.source.data[2*16:3*16]),
            self.phy.sink.qb.eq(gpio_tx_unpacker.source.data[3*16:4*16]),
        ]

        # RX.
        # ---
        # PHY -> GPIORXPacker -> [oversampling: 64->128 gather] -> optional RX RFIC FIFO ->
        # RX CDC -> RX BitMode -> RX Buffer -> Source. The gather pairs two 64-bit (one-group)
        # words into a 128-bit (two-group) word in the rfic domain.
        self.comb += [
            self.phy.source.connect(gpio_rx_packer.sink, keep={"valid", "ready"}),
            gpio_rx_packer.sink.data[0*16:1*16].eq(_sign_extend(self.phy.source.ia, 16)),
            gpio_rx_packer.sink.data[1*16:2*16].eq(_sign_extend(self.phy.source.qa, 16)),
            gpio_rx_packer.sink.data[2*16:3*16].eq(_sign_extend(self.phy.source.ib, 16)),
            gpio_rx_packer.sink.data[3*16:4*16].eq(_sign_extend(self.phy.source.qb, 16)),
        ]
        rx_stages = [gpio_rx_packer]
        if oversampling:
            # Register the rfic-domain RX stream BEFORE the gather. rx_valid (phy.source.valid)
            # is a PHY-domain FF that the placer clusters near the LVDS IOBs; it fans out to the
            # 64->128 gather's 128-bit output-register clears (source_payload_data[*].R), and that
            # long IOB->fabric route is the rfic_clk WNS limiter at 491.52MHz. A local Buffer
            # (same "for timings" pattern as tx_buffer/rx_buffer) lets the gather be driven by a
            # fabric FF placed next to it.
            self.rx_gather_ibuf = rx_gather_ibuf = ClockDomainsRenamer("rfic")(stream.Buffer(dma_layout(64)))
            rx_stages.append(rx_gather_ibuf)
            self.rx_gather = rx_gather = ClockDomainsRenamer("rfic")(stream.Converter(64, 128))
            rx_stages.append(rx_gather)
        rx_stages += [rx_rfic_fifo]
        if with_rx_fifo:
            # The deep RX FIFO's block RAM read data would otherwise drive the CDC's LUTRAM write
            # port directly (BRAM clock-to-out + a route across the FIFO's BRAMs): register it in
            # the rfic domain (same "for timings" pattern as above).
            self.rx_rfic_fifo_obuf = rx_rfic_fifo_obuf = ClockDomainsRenamer("rfic")(stream.Buffer(rx_fifo_layout))
            rx_stages.append(rx_rfic_fifo_obuf)
        if narrow_stamp:
            # Rebuild the full stamp from a registered snapshot of the live counter (taken one cycle
            # earlier, so it is never older than the word): the high part is the snapshot's, minus
            # one if the low part wrapped since the word was stamped. Exact while no word waits in
            # the FIFO 2**rx_fifo_timestamp_width cycles (17 s at 245.76 MHz for 32 bits).
            self.rx_stamp_ext = rx_stamp_ext = ClockDomainsRenamer("rfic")(stream.Buffer(rx_dw_layout))
            self.rx_pipeline_fifo = stream.Pipeline(*rx_stages)
            w        = rx_fifo_timestamp_width
            snap_lo  = Signal(w)
            snap_hi  = Signal(RX_TIMESTAMP_WIDTH - w)
            snap_hi1 = Signal(RX_TIMESTAMP_WIDTH - w)
            stamp_lo = rx_rfic_fifo_obuf.source.timestamp
            self.sync.rfic += [
                snap_lo.eq(self.rx_timestamp[:w]),
                snap_hi.eq(self.rx_timestamp[w:]),
                snap_hi1.eq(self.rx_timestamp[w:] - 1),
            ]
            self.comb += [
                rx_rfic_fifo_obuf.source.connect(rx_stamp_ext.sink, omit={"timestamp"}),
                rx_stamp_ext.sink.timestamp.eq(Cat(stamp_lo, Mux(stamp_lo > snap_lo, snap_hi1, snap_hi))),
            ]
            rx_stages = [rx_stamp_ext]
        rx_stages += [rx_cdc, rx_bitmode, rx_buffer, self.source]
        self.rx_pipeline = stream.Pipeline(*rx_stages)

        # RX Timestamp.
        # -------------
        # Counts every rfic_clk cycle; the FIFO only stores it with a valid sample word, so each
        # word reaches the sys domain stamped with the cycle it entered the FIFO (a fixed PHY/packer
        # latency after capture). In 1R1T a word holds two samples: 'b' is 'a' + 2 cycles.
        if with_rx_timestamp:
            rx_timestamp = self.rx_timestamp
            self.sync.rfic += rx_timestamp.eq(rx_timestamp + 1)
            self.comb += rx_rfic_fifo.sink.timestamp.eq(rx_timestamp)

        # RX Gain.
        # --------
        # The CTRL_OUT byte sampled in the rfic domain; the FIFO stores it with each valid sample
        # word, like the timestamp above.
        if with_rx_gain:
            self.ctrl_out_sampler = ctrl_out_sampler = AD9361CtrlOutSampler(rfic_pads.stat, cd="rfic")
            self.comb += rx_rfic_fifo.sink.gain.eq(ctrl_out_sampler.gain)

    def add_timing_constraints(self, platform):
        """Vivado timing exceptions for the oversampling (491.52 MHz rfic_clk) datapath.

        A no-op on the standard build. The exceptions cover the registered-flags CDC FIFOs and
        the retimed PRBS checkers of this core; the PHY adds its own (serializer clock groups,
        reset synchronizer) through its add_timing_constraints().

        - TX CDC FIFO output register read in the rfic domain: its read-address cone is re-read
          every cycle, but the read pointer only advances when the consumer handshakes - the PHY
          takes one group every 4 rfic_clk cycles, and the 128->64 scatter pulls a CDC word only
          every ~8 cycles - so dout is stable for many cycles before use. Relax its setup to 2
          cycles (hold 0). Scoped -from rfic_clk so the sys-side RX CDC output register (read
          back-to-back) is NOT relaxed.
        - The PRBS checkers' compare/re-seed recurrence captures on a ce the PHY asserts at most
          once per 4 rfic_clk cycles, retimed so both compare operands are stable two cycles
          before every capture by construction: the recurrence paths into the state registers
          are exact 2-cycle paths (error_r's gating flop forces the cone low on every other
          cycle). The 1R1T checker's reference pair gets the same exception (it additionally
          never carries meaningful data at 491.52 MHz: 1R1T caps DATA_CLK at 245.76 MHz).
        """
        if not self.oversampling:
            return
        platform.toolchain.pre_placement_commands += [
            "set_multicycle_path 2 -setup -from [get_clocks rfic_clk] "
            "-to [get_cells -hierarchical -filter {{NAME =~ *storage_*_dat1_reg* || "
            "NAME =~ *tx_cdc*dout*_reg*}}]",
            "set_multicycle_path 1 -hold  -from [get_clocks rfic_clk] "
            "-to [get_cells -hierarchical -filter {{NAME =~ *storage_*_dat1_reg* || "
            "NAME =~ *tx_cdc*dout*_reg*}}]",
            "set_multicycle_path 2 -setup "
            "-to [get_cells -hierarchical -filter {{NAME =~ *ad9361prbschecker*state_reg* || "
            "NAME =~ *ad9361prbschecker*error_r_reg*}}]",
            "set_multicycle_path 1 -hold "
            "-to [get_cells -hierarchical -filter {{NAME =~ *ad9361prbschecker*state_reg* || "
            "NAME =~ *ad9361prbschecker*error_r_reg*}}]",
            "set_multicycle_path 2 -setup "
            "-to [get_cells -hierarchical -filter {{NAME =~ *prbs_checker_1r1t_state* || "
            "NAME =~ *prbs_checker_1r1t_error_r*}}]",
            "set_multicycle_path 1 -hold "
            "-to [get_cells -hierarchical -filter {{NAME =~ *prbs_checker_1r1t_state* || "
            "NAME =~ *prbs_checker_1r1t_error_r*}}]",
        ]
        self.phy.add_timing_constraints(platform)

    def add_prbs(self):
        self.prbs_tx = CSRStorage(fields=[
            CSRField("enable", size=1, offset= 0, values=[
                ("``0b0``", "Disable PRBS TX."),
                ("``0b1``", "Enable  PRBS TX."),
            ])])
        self.prbs_rx = CSRStatus(fields=[
            CSRField("synced", size=1, offset= 0, values=[
                ("``0b0``", "PRBS RX Out-of-Sync."),
                ("``0b1``", "PRBS_RX Synchronized."),
            ])])

        # # #

        phy = self.phy
        mode_rfic = Signal()
        prbs_tx_enable = Signal()
        self.specials += [
            MultiReg(phy.control.fields.mode, mode_rfic, odomain="rfic"),
            MultiReg(self.prbs_tx.fields.enable, prbs_tx_enable, odomain="rfic"),
        ]

        # PRBS TX.
        # --------
        prbs_generator_2r2t = AD9361PRBSGenerator()
        prbs_generator_2r2t = ResetInserter()(prbs_generator_2r2t)
        prbs_generator_2r2t = ClockDomainsRenamer("rfic")(prbs_generator_2r2t)
        prbs_generator_1r1t = AD9361PRBS1R1TGenerator()
        prbs_generator_1r1t = ResetInserter()(prbs_generator_1r1t)
        prbs_generator_1r1t = ClockDomainsRenamer("rfic")(prbs_generator_1r1t)
        self.submodules += prbs_generator_2r2t
        self.submodules += prbs_generator_1r1t
        self.comb += [
            prbs_generator_2r2t.reset.eq(~prbs_tx_enable | mode_rfic),
            prbs_generator_1r1t.reset.eq(~prbs_tx_enable | ~mode_rfic),
            prbs_generator_2r2t.ce.eq(phy.sink.ready),
            prbs_generator_1r1t.ce.eq(phy.sink.ready),
            If(prbs_tx_enable,
                phy.sink.valid.eq(1),
                If(mode_rfic,
                    phy.sink.ia.eq(prbs_generator_1r1t.o),
                    phy.sink.qa.eq(prbs_generator_1r1t.o),
                    phy.sink.ib.eq(prbs_generator_1r1t.o_next),
                    phy.sink.qb.eq(prbs_generator_1r1t.o_next),
                ).Else(
                    phy.sink.ia.eq(prbs_generator_2r2t.o),
                    phy.sink.qa.eq(prbs_generator_2r2t.o),
                    phy.sink.ib.eq(prbs_generator_2r2t.o),
                    phy.sink.qb.eq(prbs_generator_2r2t.o),
                )
            )
        ]

        # PRBS RX.
        # --------
        # 2R2T mode: each lane (channel) carries the full PRBS sequence; check
        # ia/ib independently. 1R1T mode: the a/b slots carry two consecutive
        # samples of ONE stream (each lane sees every other PRBS value), so a
        # dedicated interleaved checker is required. Select by PHY mode.

        synced_2r2t = Signal()
        self.comb += synced_2r2t.eq(1)  # default; cleared below when a lane checker is unsynced
        for data in [phy.source.ia, phy.source.ib]:
            prbs_checker = AD9361PRBSChecker()
            prbs_checker = ClockDomainsRenamer("rfic")(prbs_checker)
            self.submodules += prbs_checker
            self.comb += [
                prbs_checker.i.eq(data),
                prbs_checker.ce.eq(phy.source.valid),
                If(~prbs_checker.synced,
                    synced_2r2t.eq(0)
                ),
            ]

        prbs_checker_1r1t = AD9361PRBS1R1TChecker()
        prbs_checker_1r1t = ClockDomainsRenamer("rfic")(prbs_checker_1r1t)
        self.submodules += prbs_checker_1r1t
        self.comb += [
            prbs_checker_1r1t.ia.eq(phy.source.ia),
            prbs_checker_1r1t.ib.eq(phy.source.ib),
            prbs_checker_1r1t.ce.eq(phy.source.valid),
        ]

        synced = Signal()
        self.comb += synced.eq(Mux(mode_rfic, prbs_checker_1r1t.synced, synced_2r2t))
        self.specials += MultiReg(synced, self.prbs_rx.fields.synced)

    def add_agc(self):
        rx_cdc = self.rx_cdc
        self.agc_count_rx1_low = AGCSaturationCount(
            ce  = rx_cdc.source.valid & rx_cdc.source.ready,
            iqs = [rx_cdc.source.data[0*16:1*16], rx_cdc.source.data[1*16:2*16]],
            threshold_reset = AGC_DEFAULT_LOW_THRESHOLD,
        )
        self.agc_count_rx1_high = AGCSaturationCount(
            ce  = rx_cdc.source.valid & rx_cdc.source.ready,
            iqs = [rx_cdc.source.data[0*16:1*16], rx_cdc.source.data[1*16:2*16]],
            threshold_reset = AGC_DEFAULT_HIGH_THRESHOLD,
        )
        self.agc_count_rx2_low = AGCSaturationCount(
            ce  = rx_cdc.source.valid & rx_cdc.source.ready,
            iqs = [rx_cdc.source.data[2*16:3*16], rx_cdc.source.data[3*16:4*16]],
            threshold_reset = AGC_DEFAULT_LOW_THRESHOLD,
        )
        self.agc_count_rx2_high = AGCSaturationCount(
            ce  = rx_cdc.source.valid & rx_cdc.source.ready,
            iqs = [rx_cdc.source.data[2*16:3*16], rx_cdc.source.data[3*16:4*16]],
            threshold_reset = AGC_DEFAULT_HIGH_THRESHOLD,
        )

    def add_active_settings(self):
        # Last stream settings programmed by host software. These scratch CSRs let an independent
        # SATA control process describe and size the stream already configured by GQRX without
        # touching the RFIC. Added after the PRBS/AGC CSRs: keeps the AD9361 CSR map (and csr.h)
        # of the previous gateware, and of upstream.
        self._active_sample_rate = CSRStorage(32,
            description="Active host stream sample rate in samples/s.")
        self._active_rx_frequency_khz = CSRStorage(32,
            description="Active RX center frequency in kHz.")
        self._active_bandwidth = CSRStorage(32,
            description="Active RX bandwidth in Hz.")
