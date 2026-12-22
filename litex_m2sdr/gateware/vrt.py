#
# This file is part of LiteX-M2SDR.
#
# Copyright (c) 2025-2026 Enjoy-Digital <enjoy-digital.fr>
# SPDX-License-Identifier: BSD-2-Clause

from enum import IntEnum

from migen import *

from litex.gen import *

from litex.soc.interconnect import stream
from litex.soc.interconnect.csr import *
from litex.soc.interconnect.packet import Header, HeaderField, Packetizer

from liteeth.frontend.stream import LiteEthStream2UDPTX

from litepcie.common import dma_layout


class VRTBool(IntEnum):
    DISABLED = 0x0
    ENABLED = 0x1


class VRTPacketType(IntEnum):
    SIG_DATA_NO_STREAM_ID = 0x0
    SIG_DATA_WITH_STREAM_ID = 0x1
    EXT_DATA_NO_STREAM_ID = 0x2
    EXT_DATA_WITH_STREAM_ID = 0x3
    CONTEXT = 0x4
    EXT_CONTEXT = 0x5
    COMMAND = 0x6
    EXT_COMMAND = 0x7


class VRTTSI(IntEnum):
    NONE = 0x0
    UTC = 0x1
    GPS = 0x2
    OTHER = 0x3


class VRTTSF(IntEnum):
    NONE = 0x0
    SAMPLE_COUNT = 0x1
    REAL_TIME = 0x2
    FREE_RUNNING = 0x3


def _natural_to_header_fields(natural, total_bytes=4):
    fields = {}
    for name, (msb, lsb) in natural.items():
        width = msb - lsb + 1
        byte = (total_bytes - 1) - (msb // 8)
        offset = (msb % 8) - width + 1 if (msb // 8) == (lsb // 8) else 0
        fields[name] = HeaderField(byte, offset, width)
    return fields


def _common_header_fields():
    return _natural_to_header_fields({
        "packet_type": (31, 28),
        "c":          (27, 27),
        "t":          (26, 26),
        "r":          (25, 24),
        "tsi":        (23, 22),
        "tsf":        (21, 20),
        "packet_count": (19, 16),
        "packet_size":  (15, 0),
    }, total_bytes=4)


signal_header_fields = {
    **_common_header_fields(),
    "stream_id":     HeaderField(4, 0, 32),
    "timestamp_int": HeaderField(8, 0, 32),
    "timestamp_fra": HeaderField(12, 0, 64),
}

signal_header_length = 20  # bytes (5x32-bit words)
signal_header = Header(signal_header_fields, length=signal_header_length, swap_field_bytes=True)


def vrt_signal_packet_description(data_width):
    return stream.EndpointDescription(
        payload_layout=[("data", data_width)],
        param_layout=signal_header.get_layout(),
    )


def vrt_signal_packet_user_description(data_width):
    return stream.EndpointDescription(
        payload_layout=[
            ("data", data_width),
            ("data_words", 16),
        ],
        param_layout=[
            ("stream_id", 32),
            ("timestamp_int", 32),
            ("timestamp_fra", 64),
        ],
    )


class VRTSignalPacketInserter(LiteXModule):
    def __init__(self, data_width=32):
        self.sink = sink = stream.Endpoint(vrt_signal_packet_user_description(data_width))
        self.source = source = stream.Endpoint([("data", data_width)])

        packet_count = Signal(4)

        self.packetizer = packetizer = Packetizer(
            sink_description=vrt_signal_packet_description(data_width),
            source_description=[("data", data_width)],
            header=signal_header,
        )

        self.comb += [
            sink.connect(packetizer.sink, omit={"data_words"}),
            packetizer.sink.packet_type.eq(VRTPacketType.SIG_DATA_WITH_STREAM_ID),
            packetizer.sink.c.eq(VRTBool.DISABLED),
            packetizer.sink.t.eq(VRTBool.DISABLED),
            packetizer.sink.r.eq(0),
            packetizer.sink.tsi.eq(VRTTSI.UTC),
            packetizer.sink.tsf.eq(VRTTSF.REAL_TIME),
            packetizer.sink.packet_count.eq(packet_count),
            packetizer.sink.packet_size.eq(sink.data_words + signal_header_length // 4),
            packetizer.source.connect(source),
        ]

        self.sync += If(source.valid & source.ready & source.last,
            packet_count.eq(packet_count + 1)
        )


class VRTSignalPacketStreamer(LiteXModule):
    def __init__(self, udp_crossbar, ip_address, udp_port, data_width=32, with_csr=True):
        self.sink = stream.Endpoint(vrt_signal_packet_user_description(data_width))

        vrt_streamer_port = udp_crossbar.get_port(udp_port, dw=data_width, cd="sys")
        self.vrt_streamer = LiteEthStream2UDPTX(
            ip_address=ip_address,
            udp_port=udp_port,
            fifo_depth=1024,
            data_width=data_width,
            with_csr=with_csr,
        )
        self.vrt_inserter = VRTSignalPacketInserter(data_width=data_width)

        self.comb += [
            self.sink.connect(self.vrt_inserter.sink),
            self.vrt_inserter.source.connect(self.vrt_streamer.sink),
            self.vrt_streamer.source.connect(vrt_streamer_port.sink),
        ]



# VITA 49.2 RX over PCIe ---------------------------------------------------------------------------
#
# With --with-rx-vrt, the RX DMA stream can be framed as VITA 49.2 signal data packets instead of
# the legacy 16-byte header + samples (vrt_rx_control.enable, off at reset; change it only while
# the RX DMA is stopped). One packet fills one DMA buffer: with header frame_cycles = W stream
# words (W = 1020 for 8192-byte buffers), a packet is 7 + 2*W + 1 32-bit words:
#
#   word 0     header: type 1 (signal data with stream ID), C=1 (class ID), T=1 (trailer),
#              TSI=1 (UTC), TSF=2 (real-time picoseconds), 4-bit packet count, packet size.
#   word 1     stream ID (vrt_rx_stream_id).
#   words 2-3  class ID: OUI (vrt_rx_class_oui), information class << 16 | packet class
#              (vrt_rx_class_codes).
#   word 4     TSI: UTC seconds of the packet's first sample.
#   words 5-6  TSF: picoseconds into that second (upper word first).
#   words 7..  payload: the RX words as streamed (sc16: one I/Q sample per word, I in the upper
#              half; 2T2R alternates A and B; sc8: two samples per word, first in the upper half).
#   last word  trailer: Calibrated Time, Valid Data, Reference Lock and Sample Loss, each with
#              its enable bit.
#
# Every word is in VITA 49 network byte order (big-endian), so a buffer can be written to disk or
# sent over UDP unchanged. Host code reading sc16 on a little-endian CPU swaps the bytes of each
# 16-bit item; the 64-bit DMA words carry the first 32-bit VRT word in their low half (first in
# memory).
#
# Time: the TSI/TSF come from the GPS, not from the board's ns clock. The AD9361 rfic_clk is a
# fixed multiple of the sample clock, and each RX word carries the rfic_clk cycle at which it was
# captured (AD9361RFIC with_rx_timestamp). VRTGPSTime latches that counter at every qualified GPS
# PPS, measures the cycles in each GPS second (the real sample rate, oscillator error included),
# and maps a stamp to UTC: TSI = the second that began at the last PPS at or before it, TSF =
# (cycles since that PPS) * 1e12 / (cycles per second). The UTC second of each PPS comes from
# UBX-NAV-TIMEUTC: the message decoded during second S (it labels S) makes the next PPS second
# S + 1; between messages the second just counts up (holdover). Same method as the bladeRF_DS
# gps_uart image (rx_sample_ts.vhd), which matched NTP to the second for 599/599 s with a worst
# per-second error of 0.33 us.

# DistributedSpectrum VITA 49.2 Class ID. 0xD2D500 ("D5" for DS) is a PLACEHOLDER: a locally
# administered, administratively assigned value (IEEE SLAP AAI quadrant, first octet xxxx0010b),
# not an IEEE registration. Replace it with an IEEE-assigned CID or OUI before interoperating with
# third-party VITA 49 equipment.
DS_VRT_OUI               = 0xD2D500
DS_VRT_INFO_CLASS_M2SDR  = 0x0001 # LiteX-M2SDR RX streams.
DS_VRT_PACKET_CLASS_SC16 = 0x0001 # sc16 I/Q, 1 channel.
DS_VRT_PACKET_CLASS_SC8  = 0x0002 # sc8  I/Q, 1 channel.
DS_VRT_PACKET_CLASS_2CH  = 0x0100 # Or-ed in: 2 channels (A, B) interleaved.

# Trailer indicator bits; each has its enable bit 12 above.
VRT_TRAILER_CALIBRATED_TIME = 19
VRT_TRAILER_VALID_DATA      = 18
VRT_TRAILER_REFERENCE_LOCK  = 17
VRT_TRAILER_SAMPLE_LOSS     = 12

VRT_TSF_PERIOD_FRAC_BITS = 32 # ps per rfic_clk cycle, unsigned Q24.32.

def _swap32(x):
    return Cat(x[24:32], x[16:24], x[8:16], x[0:8])

def _swap16x2(x):
    return Cat(x[8:16], x[0:8], x[24:32], x[16:24])

class VRTGPSTime(LiteXModule):
    """Map rfic_clk cycle stamps to GPS UTC (TSI seconds + TSF picoseconds). sys domain.

    pps:         qualified PPS pulse (GPSTime.pps_pulse).
    pps_cycles:  rfic_clk count latched at the last PPS rising edge (PPSInput.rfic_cycles). It is
                 sampled settle_cycles after the qualified pulse, which comes >= 8 cycles after
                 the edge, by when the latch has crossed to sys.
    utc_pending: a valid NAV-TIMEUTC decode since the last PPS (GPSTime.pending).
    utc_epoch:   its UTC seconds, the second that began at the last PPS (GPSTime.epoch).

    Convert: pulse `start` with `stamp`; ~70 cycles later `done` pulses with tsi/tsf/calibrated/
    ref_lock (held until the next start).

    Per PPS: record (C, S) = (pps_cycles, UTC second starting there), keep the previous record,
    and measure N = C - C_prev; period = 2**32 * 1e12 / N (serial divide). A stamp t (minus the
    offset CSR) maps to the latest record with C <= t: q, r = divmod(t - C, N), TSI = S + q,
    TSF = r * period >> 32 (serial multiply, rounded). calibrated: a UTC second has been decoded,
    the last two N agree within N/4096 (~244 ppm, so a stopped or retuned rfic_clk shows), and the
    stamp is less than 2 s past its PPS. ref_lock: the same without the UTC condition.
    """
    def __init__(self, pps, pps_cycles, utc_pending, utc_epoch, settle_cycles=32, with_csr=True):
        self.start      = Signal()   # i
        self.stamp      = Signal(64) # i
        self.done       = Signal()   # o
        self.busy       = Signal()   # o
        self.tsi        = Signal(32) # o
        self.tsf        = Signal(64) # o
        self.calibrated = Signal()   # o
        self.ref_lock   = Signal()   # o
        self.offset     = Signal(32) # i rfic_clk cycles subtracted from every stamp (CSR).

        # Records.
        self.c0, self.c1 = c0, c1 = Signal(64), Signal(64)
        self.s0, self.s1 = s0, s1 = Signal(32), Signal(32)
        self.have0 = have0 = Signal()
        self.have1 = have1 = Signal()
        self.tsi_valid  = tsi_valid = Signal()
        self.n          = n         = Signal(32)
        self.n_valid    = n_valid   = Signal()
        self.rate_ok    = rate_ok   = Signal()
        self.period     = period    = Signal(56)
        self.pps_updates = Signal(32)
        self.epoch_jumps = Signal(32)

        # # #

        # Record update: PPS -> settle -> CALC -> DIV (72 steps) -> COMMIT. A new qualified PPS
        # is >= 0.9 s away (refractory), far after this completes.
        D = (10**12) << VRT_TSF_PERIOD_FRAC_BITS
        assert D < 2**72
        pend_q   = Signal()
        epoch_q  = Signal(32)
        settle   = Signal(max=settle_cycles + 1)
        c_new    = Signal(64)
        s_new    = Signal(32)
        n_new    = Signal(32)
        n_new_ok = Signal()
        n_diff   = Signal(64)
        dd       = Signal(72)
        rem      = Signal(32)
        rem_sh   = Signal(33)
        quot     = Signal(56)
        step     = Signal(7)
        absd     = Signal(32)
        self.comb += [
            n_diff.eq(c_new - c0),
            rem_sh.eq(Cat(dd[71], rem)),
            absd.eq(Mux(n_new >= n, n_new - n, n - n_new)),
        ]

        self.rec_fsm = rec_fsm = FSM(reset_state="IDLE")
        rec_fsm.act("IDLE",
            If(pps,
                NextValue(pend_q,  utc_pending),
                NextValue(epoch_q, utc_epoch[0:32]),
                NextValue(settle,  settle_cycles),
                NextState("SETTLE"),
            )
        )
        rec_fsm.act("SETTLE",
            NextValue(settle, settle - 1),
            If(settle == 0,
                NextValue(c_new, pps_cycles),
                NextState("CALC"),
            )
        )
        rec_fsm.act("CALC",
            NextValue(n_new, n_diff[0:32]),
            NextValue(s_new, Mux(pend_q, epoch_q + 1, s0 + 1)),
            If(have0 & (c_new > c0) & (n_diff[16:64] != 0) & (n_diff[32:64] == 0),
                NextValue(n_new_ok, 1),
                NextValue(dd,   D),
                NextValue(rem,  0),
                NextValue(quot, 0),
                NextValue(step, 71),
                NextState("DIV"),
            ).Else(
                NextValue(n_new_ok, 0),
                NextState("COMMIT"),
            )
        )
        # Restoring division of the constant D by n_new: one quotient bit per cycle, MSB first.
        # n_new >= 2**16 keeps the quotient within 56 bits.
        rec_fsm.act("DIV",
            NextValue(dd, dd << 1),
            If(rem_sh >= n_new,
                NextValue(rem,  rem_sh - n_new),
                NextValue(quot, Cat(1, quot[0:55])),
            ).Else(
                NextValue(rem,  rem_sh[0:32]),
                NextValue(quot, Cat(0, quot[0:55])),
            ),
            NextValue(step, step - 1),
            If(step == 0,
                NextState("COMMIT"),
            )
        )
        rec_fsm.act("COMMIT",
            NextValue(c1,    c0),
            NextValue(s1,    s0),
            NextValue(have1, have0),
            NextValue(c0,    c_new),
            NextValue(s0,    s_new),
            NextValue(have0, 1),
            If(pend_q,
                NextValue(tsi_valid, 1),
            ),
            # The decode during second s0 should say s0; anything else means the second jumped.
            If(pend_q & tsi_valid & (epoch_q != s0),
                NextValue(self.epoch_jumps, self.epoch_jumps + 1),
            ),
            NextValue(rate_ok, n_new_ok & n_valid & (absd <= n[12:32])),
            NextValue(n_valid, n_new_ok),
            If(n_new_ok,
                NextValue(n,      n_new),
                NextValue(period, quot),
            ),
            NextValue(self.pps_updates, self.pps_updates + 1),
            NextState("IDLE"),
        )

        # Conversion: snapshot the records, select, divide by N (32 steps), multiply the remainder
        # by the period (32 steps), round.
        ts      = Signal(64)
        sc0     = Signal(64)
        sc1     = Signal(64)
        ss0     = Signal(32)
        ss1     = Signal(32)
        shave0  = Signal()
        shave1  = Signal()
        sn      = Signal(32)
        sn_ok   = Signal()
        srate   = Signal()
        stsi    = Signal()
        speriod = Signal(56)
        ge0     = Signal()
        ge1     = Signal()
        dc0     = Signal(64)
        dc1     = Signal(64)
        sbase   = Signal(32)
        div     = Signal(32)
        crem    = Signal(32)
        crem_sh = Signal(33)
        cq      = Signal(32)
        cstep   = Signal(5)
        acc     = Signal(88)
        mr      = Signal(32)
        self.comb += [
            ge0.eq(shave0 & (ts >= sc0)),
            ge1.eq(shave1 & (ts >= sc1)),
            dc0.eq(ts - sc0),
            dc1.eq(ts - sc1),
            crem_sh.eq(Cat(div[31], crem)),
        ]

        self.conv_fsm = conv_fsm = FSM(reset_state="IDLE")
        self.comb += self.busy.eq(~conv_fsm.ongoing("IDLE"))
        conv_fsm.act("IDLE",
            If(self.start,
                NextValue(ts,      self.stamp - self.offset),
                NextValue(sc0,     c0),
                NextValue(sc1,     c1),
                NextValue(ss0,     s0),
                NextValue(ss1,     s1),
                NextValue(shave0,  have0),
                NextValue(shave1,  have1),
                NextValue(sn,      n),
                NextValue(sn_ok,   n_valid),
                NextValue(srate,   rate_ok),
                NextValue(stsi,    tsi_valid),
                NextValue(speriod, period),
                NextState("SELECT"),
            )
        )
        conv_fsm.act("SELECT",
            NextValue(crem,  0),
            NextValue(cq,    0),
            NextValue(cstep, 31),
            If(ge0 & (dc0[32:64] == 0) & sn_ok,
                NextValue(div,   dc0[0:32]),
                NextValue(sbase, ss0),
                NextState("DIV"),
            ).Elif(ge1 & (dc1[32:64] == 0) & sn_ok,
                NextValue(div,   dc1[0:32]),
                NextValue(sbase, ss1),
                NextState("DIV"),
            ).Else(
                # No usable record (no PPS yet, no rate, or a stamp > 2**32 cycles past it).
                NextValue(self.tsi,        Mux(shave0, ss0, 0)),
                NextValue(self.tsf,        0),
                NextValue(self.calibrated, 0),
                NextValue(self.ref_lock,   0),
                NextState("DONE"),
            )
        )
        # q, r = divmod(dc, N).
        conv_fsm.act("DIV",
            NextValue(div, div << 1),
            If(crem_sh >= sn,
                NextValue(crem, crem_sh - sn),
                NextValue(cq,   Cat(1, cq[0:31])),
            ).Else(
                NextValue(crem, crem_sh[0:32]),
                NextValue(cq,   Cat(0, cq[0:31])),
            ),
            NextValue(cstep, cstep - 1),
            If(cstep == 0,
                NextState("MUL_INIT"),
            )
        )
        conv_fsm.act("MUL_INIT",
            NextValue(mr,    crem),
            NextValue(acc,   0),
            NextValue(cstep, 31),
            NextState("MUL"),
        )
        # acc = r * period, remainder bits MSB first.
        conv_fsm.act("MUL",
            NextValue(acc, (acc << 1) + Mux(mr[31], speriod, 0)),
            NextValue(mr,  mr << 1),
            NextValue(cstep, cstep - 1),
            If(cstep == 0,
                NextState("ROUND"),
            )
        )
        conv_fsm.act("ROUND",
            NextValue(self.tsi,        sbase + cq),
            NextValue(self.tsf,        (acc + (1 << (VRT_TSF_PERIOD_FRAC_BITS - 1)))[VRT_TSF_PERIOD_FRAC_BITS:88]),
            NextValue(self.calibrated, stsi & srate & (cq <= 1)),
            NextValue(self.ref_lock,   srate & (cq <= 1)),
            NextState("DONE"),
        )
        conv_fsm.act("DONE",
            self.done.eq(1),
            NextState("IDLE"),
        )

        if with_csr:
            self.add_csr()

    def add_csr(self):
        self._offset = CSRStorage(32, reset=0, description=
            "rfic_clk cycles subtracted from each RX stamp before the UTC mapping (RX pipeline latency).")
        self._status = CSRStatus(fields=[
            CSRField("utc_valid",  size=1, offset=0, description="A UTC second has been decoded (TSI is UTC)."),
            CSRField("pps_record", size=1, offset=1, description="At least one PPS has been recorded."),
            CSRField("rate_valid", size=1, offset=2, description="The last GPS second gave a usable cycle count."),
            CSRField("rate_ok",    size=1, offset=3, description="The last two cycle counts agree within 1/4096."),
        ])
        self._rate        = CSRStatus(32, description="rfic_clk cycles in the last GPS second.")
        self._second      = CSRStatus(32, description="UTC second that began at the last PPS.")
        self._pps_updates = CSRStatus(32, description="PPS records taken.")
        self._epoch_jumps = CSRStatus(32, description="Decodes whose second disagreed with the running count.")
        self.comb += [
            self.offset.eq(self._offset.storage),
            self._status.fields.utc_valid.eq(self.tsi_valid),
            self._status.fields.pps_record.eq(self.have0),
            self._status.fields.rate_valid.eq(self.n_valid),
            self._status.fields.rate_ok.eq(self.rate_ok),
            self._rate.status.eq(self.n),
            self._second.status.eq(self.s0),
            self._pps_updates.status.eq(self.pps_updates),
            self._epoch_jumps.status.eq(self.epoch_jumps),
        ]

class VRTRXFramer(LiteXModule):
    """Rewrite RX header-inserter frames into VITA 49.2 signal data packets (64-bit stream).

    sink: frames from the RX header inserter running with sink_stamp (header enabled): the header
    word (first), the rfic_clk stamp word, then frame_cycles payload words. source: one packet per
    frame, frame_cycles + 4 words (prologue 3.5 words, payload shifted by half a word, trailer
    0.5). Disabled, the stream passes through unchanged. See the VITA 49.2 section above.
    """
    def __init__(self, time, with_csr=True):
        self.sink   = sink   = stream.Endpoint(dma_layout(64))
        self.source = source = stream.Endpoint(dma_layout(64))
        self.time   = time # VRTGPSTime (its CSRs land under this module's).

        self.reset        = Signal()   # i Restart framing (the RX header inserter's reset).
        self.enable       = Signal()   # i (CSR).
        self.frame_cycles = Signal(32) # i Payload words per frame (the header frame_cycles).
        self.item16       = Signal(reset=1) # i Payload items are 16-bit (sc16); else 8-bit/raw.
        self.stream_id    = Signal(32)
        self.class_oui    = Signal(24, reset=DS_VRT_OUI)
        self.class_codes  = Signal(32, reset=(DS_VRT_INFO_CLASS_M2SDR << 16) | DS_VRT_PACKET_CLASS_SC16)

        self.packets      = Signal(32) # o Packets sent.
        self.loss_count   = Signal(32) # o Packets flagged with Sample Loss.
        self.uncal_count  = Signal(32) # o Packets sent without Calibrated Time.
        self.last_tsi     = Signal(32) # o
        self.last_tsf     = Signal(64) # o

        # # #

        frame_cycles_eff = Signal(32)
        packet_size      = Signal(16)
        self.sync += [
            frame_cycles_eff.eq(Mux(self.frame_cycles == 0, 1, self.frame_cycles)),
            packet_size.eq(2*frame_cycles_eff + 8),
        ]

        def payload(x):
            return Mux(self.item16, _swap16x2(x), x)

        pkt_count  = Signal(4)
        count      = Signal(32)
        hold       = Signal(32)
        tsi        = Signal(32)
        tsf        = Signal(64)
        cal        = Signal()
        lock       = Signal()
        loss       = Signal()
        t_prev     = Signal(64)
        d_nom      = Signal(32)
        have_prev  = Signal()
        have_delta = Signal()
        delta      = Signal(32)
        self.comb += delta.eq(sink.data[0:32] - t_prev[0:32])

        header = Cat(
            packet_size,                                       # 15-0  : packet size (words).
            pkt_count,                                         # 19-16 : packet count.
            C(VRTTSF.REAL_TIME, 2),                            # 21-20 : TSF.
            C(VRTTSI.UTC, 2),                                  # 23-22 : TSI.
            C(0, 1),                                           # 24    : signal time data.
            C(0, 1),                                           # 25    : not-V49.0 indicator.
            C(1, 1),                                           # 26    : trailer present.
            C(1, 1),                                           # 27    : class ID present.
            C(VRTPacketType.SIG_DATA_WITH_STREAM_ID, 4),       # 31-28 : packet type.
        )
        trailer = Signal(32)
        self.comb += [
            trailer[VRT_TRAILER_CALIBRATED_TIME + 12].eq(1),
            trailer[VRT_TRAILER_VALID_DATA      + 12].eq(1),
            trailer[VRT_TRAILER_REFERENCE_LOCK  + 12].eq(1),
            trailer[VRT_TRAILER_SAMPLE_LOSS     + 12].eq(1),
            trailer[VRT_TRAILER_CALIBRATED_TIME].eq(cal),
            trailer[VRT_TRAILER_VALID_DATA].eq(1),
            trailer[VRT_TRAILER_REFERENCE_LOCK].eq(lock),
            trailer[VRT_TRAILER_SAMPLE_LOSS].eq(loss),
        ]

        self.comb += time.stamp.eq(sink.data)

        self.fsm = fsm = ResetInserter()(FSM(reset_state="IDLE"))
        self.comb += fsm.reset.eq(self.reset | ~self.enable)
        fsm.act("IDLE",
            If(~self.enable,
                sink.connect(source),
            ).Else(
                # Drop the inserter's header word (and anything before it), then take its stamp.
                sink.ready.eq(1),
                If(sink.valid & sink.first,
                    NextState("STAMP"),
                )
            )
        )
        fsm.act("STAMP",
            sink.ready.eq(1),
            If(sink.valid,
                time.start.eq(1),
                # Sample loss: the stamp step from the last frame is longer than the shortest step
                # seen since the stream started (words were dropped where they enter the fabric,
                # the only place the stream cannot wait; a loss only lengthens the step).
                NextValue(loss, have_delta & (delta > d_nom)),
                If(~have_delta | (delta < d_nom),
                    NextValue(d_nom, delta),
                ),
                NextValue(t_prev, sink.data),
                NextValue(have_prev, 1),
                NextValue(have_delta, have_prev),
                NextState("WAIT"),
            )
        )
        fsm.act("WAIT",
            If(time.done,
                NextValue(tsi,  time.tsi),
                NextValue(tsf,  time.tsf),
                NextValue(cal,  time.calibrated),
                NextValue(lock, time.ref_lock),
                NextState("H0"),
            )
        )
        fsm.act("H0",
            source.valid.eq(1),
            source.first.eq(1),
            source.data.eq(Cat(_swap32(header), _swap32(self.stream_id))),
            If(source.ready,
                NextState("H1"),
            )
        )
        fsm.act("H1",
            source.valid.eq(1),
            source.data.eq(Cat(_swap32(Cat(self.class_oui, C(0, 8))), _swap32(self.class_codes))),
            If(source.ready,
                NextState("H2"),
            )
        )
        fsm.act("H2",
            source.valid.eq(1),
            source.data.eq(Cat(_swap32(tsi), _swap32(tsf[32:64]))),
            If(source.ready,
                NextValue(hold,  _swap32(tsf[0:32])),
                NextValue(count, 0),
                NextState("PAYLOAD"),
            )
        )
        fsm.act("PAYLOAD",
            source.valid.eq(sink.valid),
            sink.ready.eq(source.ready),
            source.data.eq(Cat(hold, payload(sink.data[0:32]))),
            If(sink.valid & source.ready,
                NextValue(hold,  payload(sink.data[32:64])),
                NextValue(count, count + 1),
                If(count == (frame_cycles_eff - 1),
                    NextState("TRAILER"),
                )
            )
        )
        fsm.act("TRAILER",
            source.valid.eq(1),
            source.last.eq(1),
            source.data.eq(Cat(hold, _swap32(trailer))),
            If(source.ready,
                NextValue(pkt_count, pkt_count + 1),
                NextState("IDLE"),
            )
        )

        # Status (not reset by the stream restarts).
        sent = Signal()
        self.comb += sent.eq(fsm.ongoing("TRAILER") & source.ready)
        self.sync += If(sent,
            self.packets.eq(self.packets + 1),
            If(loss, self.loss_count.eq(self.loss_count + 1)),
            If(~cal, self.uncal_count.eq(self.uncal_count + 1)),
            self.last_tsi.eq(tsi),
            self.last_tsf.eq(tsf),
        )

        if with_csr:
            self.add_csr()

    def add_csr(self):
        self._control = CSRStorage(fields=[
            CSRField("enable", size=1, offset=0, reset=0, values=[
                ("``0b0``", "Legacy RX frames (16-byte header + samples)."),
                ("``0b1``", "VITA 49.2 packets (needs header_enable; header frame_cycles = buffer words - 4)."),
            ]),
        ], description="VITA 49.2 RX framing. Change only while the RX DMA is stopped.")
        self._stream_id   = CSRStorage(32, reset=0, description="VRT stream ID.")
        self._class_oui   = CSRStorage(24, reset=DS_VRT_OUI, description="VRT class ID OUI.")
        self._class_codes = CSRStorage(32, reset=self.class_codes.reset.value,
            description="VRT class ID: information class << 16 | packet class.")
        self._packets     = CSRStatus(32, description="VRT packets sent.")
        self._sample_loss = CSRStatus(32, description="VRT packets sent with the Sample Loss indicator.")
        self._uncalibrated = CSRStatus(32, description="VRT packets sent without Calibrated Time.")
        self._last_tsi    = CSRStatus(32, description="TSI of the last packet.")
        self._last_tsf    = CSRStatus(64, description="TSF (ps) of the last packet.")
        self.comb += [
            self.enable.eq(self._control.fields.enable),
            self.stream_id.eq(self._stream_id.storage),
            self.class_oui.eq(self._class_oui.storage),
            self.class_codes.eq(self._class_codes.storage),
            self._packets.status.eq(self.packets),
            self._sample_loss.status.eq(self.loss_count),
            self._uncalibrated.status.eq(self.uncal_count),
            self._last_tsi.status.eq(self.last_tsi),
            self._last_tsf.status.eq(self.last_tsf),
        ]
