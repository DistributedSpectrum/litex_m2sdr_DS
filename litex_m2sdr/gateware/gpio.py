#
# This file is part of LiteX-M2SDR.
#
# Copyright (c) 2025-2026 Enjoy-Digital <enjoy-digital.fr>
# Sponsored by tii.ae.
# SPDX-License-Identifier: BSD-2-Clause

from migen import *

from litex.build.io import DDRTristate

from migen.genlib.cdc import MultiReg

from litex.soc.interconnect.csr import *

from litex.gen import *

from litepcie.common import *

# GPIO RX Packer -----------------------------------------------------------------------------------

class GPIORXPacker(LiteXModule):
    """
    Packs 4 GPIO inputs into the 4 spare bits of a 16-bit RX I/Q stream using DDR.

    Data Format (64-bit stream):
        Before Packing (sink.data from RFIC):
        +------------------------------------------------------------------+
        | 63      48|47       32|31       16|15        0| <- Bit Positions |
        | QB        | IB        | QA        | IA        | <- 16-bit Fields |
        |[15..0]    |[15..0]    |[15..0]    |[15..0]    |                  |
        |SSSSDDDDDDD|SSSSDDDDDDD|SSSSDDDDDDD|SSSSDDDDDDD| <- Layout        |
        +------------------------------------------------------------------+
        - Each 16-bit field (IA, QA, IB, QB) contains a 12-bit I/Q sample.
        - S = sign-extended bits [15:12], D = data bits [11:0].

        After Packing (source.data to Pipeline):
        +------------------------------------------------------------------+
        | 63      48|47       32|31       16|15        0| <- Bit Positions |
        | QB        | IB        | QA        | IA        | <- 16-bit Fields |
        |[15..0]    |[15..0]    |[15..0]    |[15..0]    |                  |
        |0000DDDDDDD|iiiiDDDDDDD|0000DDDDDDD|IIIIDDDDDDD| <- Layout        |
        +------------------------------------------------------------------+
        - IIII = 4-bit GPIO data (i1) inserted into IA[15:12] (first clock edge).
        - iiii = 4-bit GPIO data (i2) inserted into IB[15:12] (second clock edge).
        - QA[15:12] and QB[15:12] are zeroed.
        - DDDDDDD (bits [11:0]) remain unchanged from the original I/Q data.
    """
    def __init__(self):
        self.enable  = Signal()                                 # GPIO Module Enable.
        self.i1      = Signal(4)                                # GPIO Inputs (first edge).
        self.i2      = Signal(4)                                # GPIO Inputs (second edge).
        self.sink    = sink   = stream.Endpoint(dma_layout(64)) # Input  I/Q stream (12-bit data).
        self.source  = source = stream.Endpoint(dma_layout(64)) # Output I/Q stream (12-bit + 4-bit GPIO).

        # # #

        # Connect Sink to Source.
        self.comb += sink.connect(source)

        # Input Mapping.
        enable = Signal()
        self.specials += MultiReg(self.enable, enable, "rfic")
        self.comb += If(enable,
            source.data[0*16+12:1*16].eq(self.i1),  # Pack GPIO i1 into IA[15:12].
            source.data[1*16+12:2*16].eq(0),        # QA[15:12] zeroed.
            source.data[2*16+12:3*16].eq(self.i2),  # Pack GPIO i2 into IB[15:12].
            source.data[3*16+12:4*16].eq(0),        # QB[15:12] zeroed.
        )

# GPIO TX Unpacker ---------------------------------------------------------------------------------

class GPIOTXUnpacker(LiteXModule):
    """
    Unpacks 4 GPIO outputs and tristate controls from a 16-bit TX I/Q stream using DDR.

    Data Format (64-bit stream):
        Input (sink.data from Pipeline):
        +------------------------------------------------------------------+
        | 63      48|47       32|31       16|15        0| <- Bit Positions |
        | QB        | IB        | QA        | IA        | <- 16-bit Fields |
        |[15..0]    |[15..0]    |[15..0]    |[15..0]    |                  |
        |TTTTDDDDDDD|OOOODDDDDDD|ttttDDDDDDD|ooooDDDDDDD| <- Layout        |
        +------------------------------------------------------------------+
        - oooo = 4-bit GPIO Outputs (o1) in IA[15:12] (first edge).
        - tttt = 4-bit Tristate Controls (oe1) in QA[15:12] (first edge).
        - OOOO = 4-bit GPIO Outputs (o2) in IB[15:12] (second edge).
        - TTTT = 4-bit Tristate Controls (oe2) in QB[15:12] (second edge).
        - DDDDDDD = 12-bit I/Q data in [11:0] of all fields.

        Output (source.data to RFIC):
        +------------------------------------------------------------------+
        | 63      48|47       32|31       16|15        0| <- Bit Positions |
        | QB        | IB        | QA        | IA        | <- 16-bit Fields |
        |[15..0]    |[15..0]    |[15..0]    |[15..0]    |                  |
        |TTTTDDDDDDD|OOOODDDDDDD|ttttDDDDDDD|ooooDDDDDDD| <- Layout        |
        +------------------------------------------------------------------+
        - Identical to input; full 16-bit words passed to PHY unchanged.
        - o1, oe1 extracted from IA[15:12], QA[15:12] (first edge).
        - o2, oe2 extracted from IB[15:12], QB[15:12] (second edge).
    """
    def __init__(self):
        self.enable = Signal()                                # GPIO Module Enable.
        self.o1     = Signal(4)                               # GPIO Outputs (first edge).
        self.oe1    = Signal(4)                               # Tristate Controls (first edge).
        self.o2     = Signal(4)                               # GPIO Outputs (second edge).
        self.oe2    = Signal(4)                               # Tristate Controls (second edge).
        self.sink   = sink   = stream.Endpoint(dma_layout(64)) # Input  I/Q stream (12-bit + 4-bit GPIO).
        self.source = source = stream.Endpoint(dma_layout(64)) # Output I/Q stream (12-bit data).

        # # #

        # Connect Sink to Source.
        self.comb += sink.connect(source)

        # Output Mapping.
        enable = Signal()
        self.specials += MultiReg(self.enable, enable, "rfic")
        self.comb += If(enable,
            self.o1.eq( source.data[0*16+12:1*16]), # Unpack GPIO o1 from IA[15:12].
            self.oe1.eq(source.data[1*16+12:2*16]), # Unpack tristate oe1 from QA[15:12].
            self.o2.eq( source.data[2*16+12:3*16]), # Unpack GPIO o2 from IB[15:12].
            self.oe2.eq(source.data[3*16+12:4*16]), # Unpack tristate oe2 from QB[15:12].
        )

# GPIO ---------------------------------------------------------------------------------------------

class GPIO(LiteXModule):
    """
    GPIO Module for LiteX M2SDR with CSR control and Packer/Unpacker integration using DDR.

    Features:
    - 4-bit GPIO with DDR synchronous RX sampling and TX driving.
    - Switch between Packer/Unpacker or CSR control with optional loopback mode.
    - Tristate control via CSR.
    - Loopback mode connects o1 to i1 and o2 to i2 internally, bypassing DDRTristate.
    """
    def __init__(self, rx_packer, tx_unpacker):
        # IO Signals
        self.o1  = Signal(4)  # Output data (first edge).
        self.o2  = Signal(4)  # Output data (second edge).
        self.oe1 = Signal(4)  # Output enable (first edge,  1=drive, 0=tristate).
        self.oe2 = Signal(4)  # Output enable (second edge, 1=drive, 0=tristate).
        self.i1  = Signal(4)  # Input data (first edge).
        self.i2  = Signal(4)  # Input data (second edge).

        # # #

        # GPIO Control/Status Registers ------------------------------------------------------------

        self._control = CSRStorage(fields=[
            CSRField("enable", size=1, offset=0, values=[
                ("``0b0``", "GPIO module disabled."),
                ("``0b1``", "GPIO module enabled."),
            ], description="Enable/disable GPIO functionality."),
            CSRField("source", size=1, offset=1, values=[
                ("``0b0``", "GPIO controlled by Packer/Unpacker."),
                ("``0b1``", "GPIO controlled by CSR."),
            ], description="Select GPIO control source."),
            CSRField("loopback", size=1, offset=2, values=[
                ("``0b0``", "Normal operation (DDRTristate active)."),
                ("``0b1``", "Loopback mode (o1 to i1, o2 to i2)."),
            ], description="Enable/disable internal loopback mode."),
        ])

        self._o = CSRStorage(fields=[
            CSRField("data", size=4, offset=0, values=[
                ("``0b0000``", "All GPIO outputs low."),
                ("``0b1111``", "All GPIO outputs high."),
            ], description="GPIO output data when in CSR mode."),
        ])

        self._oe = CSRStorage(fields=[
            CSRField("enable", size=4, offset=0, values=[
                ("``0b0000``", "All GPIO pins tristated."),
                ("``0b1111``", "All GPIO pins driven."),
            ], description="Output enable (tristate control) when in CSR mode."),
        ])

        self._i = CSRStatus(fields=[
            CSRField("data", size=4, offset=0, values=[
                ("``0b0000``", "All GPIO inputs low."),
                ("``0b1111``", "All GPIO inputs high."),
            ], description="GPIO input data."),
        ])

        # GPIO Control Logic -----------------------------------------------------------------------

        self.comb += [
            # GPIO Enable.
            # ------------
            If(self._control.fields.enable,
                rx_packer.enable.eq(1),
                tx_unpacker.enable.eq(1),
            ),

            # GPIO Outputs.
            # -------------

            # Default to tristate, overridden by enable and mode
            self.o1.eq(0),  # Default: All outputs low (first edge).
            self.o2.eq(0),  # Default: All outputs low (second edge).
            self.oe1.eq(0), # Default: All outputs tristated (first edge).
            self.oe2.eq(0), # Default: All outputs tristated (second edge).

            # Packer/Unpacker mode.
            If(self._control.fields.source == 0,
                self.o1.eq( tx_unpacker.o1),
                self.oe1.eq(tx_unpacker.oe1),
                self.o2.eq( tx_unpacker.o2),
                self.oe2.eq(tx_unpacker.oe2),
            ),
            # CSR mode (duplicate data across edges).
            If(self._control.fields.source == 1,
                self.o1.eq( self._o.fields.data),
                self.o2.eq( self._o.fields.data),
                self.oe1.eq(self._oe.fields.enable),
                self.oe2.eq(self._oe.fields.enable),
            ),

            # GPIO Inputs.
            # ------------
            If(self._control.fields.loopback,
                self._i.fields.data.eq(self.o1),
                rx_packer.i1.eq(self.o1),  # Loop o1  (first edge) to i1.
                rx_packer.i2.eq(self.o2),  # Loop o2 (second edge) to i2.
            ).Else(
                self._i.fields.data.eq(self.i1),
                rx_packer.i1.eq(self.i1),
                rx_packer.i2.eq(self.i2),
            ),
        ]

    def connect_to_pads(self, pads):
        self.i_async = Signal(len(pads))
        for i in range(len(pads)):
            self.specials += DDRTristate(pads[i],
                # Clk.
                clk = ClockSignal("rfic"),

                # Output.
                o1  = self.o1[i],
                o2  = self.o2[i],
                oe1 = self.oe1[i],
                oe2 = self.oe2[i],

                # Input.
                i1  = self.i1[i],
                i2  = self.i2[i],

                # Input (Async).
                i_async = self.i_async[i],
            )

# M.2 Breakout GPIO --------------------------------------------------------------------------------

# Pins of the LiteX-M2SDR M.2 breakout's timing/GPIO headers (platform resource "m2_gpio"), in
# resource order. All are 3.3 V LVCMOS straight into the FPGA through a 33 ohm series resistor.
M2_GPIO_PINS = [
    # (name,     M.2 pin, FPGA, breakout,                     output function)
    ("pps_in",   22, "K18", "J3.3 GPS timepulse",              None),
    ("pps_out",  24, "Y18", "J4.1 to the Jetson",              "PPS forward (the PPS_IN level)"),
    ("gpio1",    28, "A19", "J3.2 GPS EXTINT, J4.5 (330 ohm)", None),
    ("gpio2",    30, "A18", "J7.3 GPS UART TX -> FPGA",        None),
    ("gpio3",    32, "A21", "J7.2 FPGA -> GPS UART RX",        "GPS UART TX (idle high)"),
    ("gpio4",    34, "A20", "J5.5 spare",                      None),
    ("gpio5",    36, "B20", "J5.3 spare",                      None),
]
M2_GPIO_PPS_IN, M2_GPIO_PPS_OUT, M2_GPIO_GPIO1, M2_GPIO_GPIO2, M2_GPIO_GPIO3, M2_GPIO_GPIO4, M2_GPIO_GPIO5 = range(7)

class M2BreakoutGPIO(LiteXModule):
    """Host-controlled tristate GPIO on every M.2 breakout header pin.

    Per pin: oe/out (drive it low or high), func (hand an output pin to its gateware function)
    and in (the synchronized pin level, always readable). At reset every pin is an input (high-Z),
    so the image is safe on a carrier without the breakout. The pins' input functions (PPS_IN to
    the PPS/GPS cores, GPIO2 to the GPS UART receiver) always see the pin through `i`, whatever
    the host drives; func only exists on pps_out and gpio3 and is ignored elsewhere.

    Caution: pps_in, gpio1 and gpio2 are driven by the GPS card on the breakout (timepulse,
    EXTINT/Jetson line, UART TX). Driving them from the FPGA fights that output through the 33 ohm
    series resistor (330 ohm on the Jetson side of gpio1); keep them as inputs unless the GPS
    cable is unplugged.
    """
    def __init__(self, pads):
        n = len(pads)
        assert n == len(M2_GPIO_PINS)
        self.i      = Signal(n) # o Raw pad inputs (asynchronous).
        self.func_o = Signal(n) # i Output function values (pins with a function only).
        func_mask   = sum(1 << k for k, p in enumerate(M2_GPIO_PINS) if p[4] is not None)

        def fields(desc):
            return [CSRField(p[0], size=1, offset=k, description=f"{p[0]} (M.2 {p[1]}, {p[2]}, {p[3]}): {desc}")
                for k, p in enumerate(M2_GPIO_PINS)]
        self._oe   = CSRStorage(fields=fields("1 = the FPGA drives the pin with out."),
            description="Output enable per pin (0 = input/high-Z, the reset value).")
        self._out  = CSRStorage(fields=fields("level driven when oe is set."),
            description="Output level per pin.")
        self._func = CSRStorage(fields=fields("1 = the pin outputs its gateware function (pps_out, gpio3 only)."),
            description="Output function per pin; overrides oe/out. Ignored on pins without a function.")
        self._in   = CSRStatus(fields=fields("synchronized pin level."),
            description="Pin levels (2-flop synchronized).")
        self._func_mask = CSRStatus(n, reset=func_mask, description="Pins that have an output function.")

        # # #

        for k in range(n):
            t = TSTriple()
            self.specials += t.get_tristate(pads[k])
            func = Signal()
            self.comb += [
                func.eq(self._func.storage[k] & ((func_mask >> k) & 1)),
                t.oe.eq(func | self._oe.storage[k]),
                t.o.eq(Mux(func, self.func_o[k], self._out.storage[k])),
                self.i[k].eq(t.i),
            ]
        in_sync = Signal(n)
        self.specials += MultiReg(self.i, in_sync)
        self.comb += [getattr(self._in.fields, p[0]).eq(in_sync[k]) for k, p in enumerate(M2_GPIO_PINS)]
