#!/usr/bin/env python3
#
# This file is part of LiteX-M2SDR.
#
# SPDX-License-Identifier: BSD-2-Clause

# VITA 49.2 RX over PCIe (gateware/vrt.py VRTGPSTime + VRTRXFramer) and the RX header inserter's
# sink stamp (gateware/header.py): rfic_clk stamps -> GPS UTC TSI/TSF, packet layout, byte order,
# trailer flags.

import random

from migen import *
from migen.sim import passive

from litex.gen.sim import run_simulation

from litex_m2sdr.gateware.vrt import (
    VRTGPSTime, VRTRXFramer, DS_VRT_OUI, DS_VRT_INFO_CLASS_M2SDR, DS_VRT_PACKET_CLASS_SC16,
    VRT_TSF_PERIOD_FRAC_BITS,
)
from litex_m2sdr.gateware.header import HeaderInserterExtractor

N_RATE = 245_760_037        # rfic_clk cycles per GPS second (245.76 MHz, +0.15 ppm).
S0     = 1_800_000_000      # UTC second of the first recorded PPS.
C0     = 10_000             # rfic_clk count at the first PPS.

def pps_cycles(k, n=N_RATE):
    return C0 + k*n

# Model --------------------------------------------------------------------------------------------

def model_time(t, records, n, rate_ok=True, utc_valid=True, offset=0):
    """(tsi, tsf_ps, calibrated) the gateware should give for stamp t. records: [(C, S), ...]
    latest last (only the last two are kept)."""
    t -= offset
    (c1, s1), (c0, s0) = records[-2], records[-1]
    if t >= c0:
        c, s = c0, s0
    elif t >= c1:
        c, s = c1, s1
    else:
        return None
    q, r = divmod(t - c, n)
    period = (10**12 << VRT_TSF_PERIOD_FRAC_BITS) // n
    tsf = (r*period + (1 << (VRT_TSF_PERIOD_FRAC_BITS - 1))) >> VRT_TSF_PERIOD_FRAC_BITS
    # The fixed-point TSF is within 1 ps of the exact value.
    assert abs(tsf - r*10**12/n) <= 1.0
    return s + q, tsf, utc_valid and rate_ok and q <= 1

def bswap32(x):
    return int.from_bytes(x.to_bytes(4, "little"), "big")

# Helpers ------------------------------------------------------------------------------------------

def drive_pps(dut, k, pending=True, n=N_RATE):
    """One qualified PPS k (second S0 + k), preceded by the decode of second S0 + k - 1."""
    yield dut.pps_cycles.eq(pps_cycles(k, n))
    yield dut.pending.eq(int(pending))
    yield dut.epoch.eq(S0 + k - 1)
    yield dut.pps.eq(1)
    yield
    yield dut.pps.eq(0)
    yield
    yield dut.pending.eq(0)
    for _ in range(120): # settle + 72-step divide + commit.
        yield

class GPSTimeDUT(Module):
    def __init__(self):
        self.pps        = Signal()
        self.pps_cycles = Signal(64)
        self.pending    = Signal()
        self.epoch      = Signal(40)
        self.submodules.time = VRTGPSTime(self.pps, self.pps_cycles, self.pending, self.epoch,
            settle_cycles=4, with_csr=False)

def convert(dut, stamp):
    yield dut.time.stamp.eq(stamp)
    yield dut.time.start.eq(1)
    yield
    yield dut.time.start.eq(0)
    while not (yield dut.time.done):
        yield
    return ((yield dut.time.tsi), (yield dut.time.tsf), (yield dut.time.calibrated),
            (yield dut.time.ref_lock))

# VRTGPSTime ---------------------------------------------------------------------------------------

def test_vrt_gps_time_maps_stamps_to_utc():
    dut = GPSTimeDUT()
    results = {}

    def gen():
        # Before any PPS: no record, not calibrated.
        results["none"] = yield from convert(dut, 12345)
        # Two PPS: a rate exists but has not been confirmed by a second one.
        yield from drive_pps(dut, 0)
        yield from drive_pps(dut, 1)
        results["one_rate"] = yield from convert(dut, pps_cycles(1) + 1000)
        yield from drive_pps(dut, 2)
        yield from drive_pps(dut, 3)
        assert (yield dut.time.n) == N_RATE
        assert (yield dut.time.rate_ok) == 1
        assert (yield dut.time.s0) == S0 + 3
        c3 = pps_cycles(3)
        for name, t in [
            ("at_pps",      c3),
            ("one",         c3 + 1),
            ("half",        c3 + N_RATE//2),
            ("last",        c3 + N_RATE - 1),
            ("before",      c3 - 10),            # Still in the previous second (record k=2).
            ("holdover1",   c3 + N_RATE + 5),    # A missed PPS: q = 1, still calibrated.
            ("holdover2",   c3 + 2*N_RATE + 3),  # Two missed: q = 2, not calibrated.
            ("stale",       pps_cycles(2) - 1),  # Older than both records.
        ]:
            results[name] = yield from convert(dut, t)

    run_simulation(dut, [gen()])

    tsi, tsf, cal, lock = results["none"]
    assert (tsf, cal, lock) == (0, 0, 0)
    tsi, tsf, cal, lock = results["one_rate"]
    assert cal == 0 and lock == 0 and tsi == S0 + 1  # Times still mapped, just not flagged.

    records = [(pps_cycles(2), S0 + 2), (pps_cycles(3), S0 + 3)]
    c3 = pps_cycles(3)
    for name, t in [("at_pps", c3), ("one", c3 + 1), ("half", c3 + N_RATE//2),
                    ("last", c3 + N_RATE - 1), ("before", c3 - 10),
                    ("holdover1", c3 + N_RATE + 5), ("holdover2", c3 + 2*N_RATE + 3)]:
        tsi, tsf, cal = model_time(t, records, N_RATE)
        got = results[name]
        assert got[:3] == (tsi, tsf, int(cal)), f"{name}: got {got}, want {(tsi, tsf, cal)}"
    assert abs(results["half"][1] - (N_RATE//2)*10**12/N_RATE) <= 1
    assert results["stale"][2:] == (0, 0)

def test_vrt_gps_time_holdover_without_decodes_and_epoch_jumps():
    dut = GPSTimeDUT()
    out = {}

    def gen():
        yield from drive_pps(dut, 0)
        yield from drive_pps(dut, 1)
        # No decode before PPS 2 and 3: the second counts on.
        yield from drive_pps(dut, 2, pending=False)
        yield from drive_pps(dut, 3, pending=False)
        out["s_holdover"] = (yield dut.time.s0)
        # A decode that disagrees with the running second (receiver stepped by 5 s).
        yield dut.pps_cycles.eq(pps_cycles(4))
        yield dut.pending.eq(1)
        yield dut.epoch.eq(S0 + 3 + 5)
        yield dut.pps.eq(1)
        yield
        yield dut.pps.eq(0)
        yield dut.pending.eq(0)
        for _ in range(120):
            yield
        out["s_jump"] = (yield dut.time.s0)
        out["jumps"]  = (yield dut.time.epoch_jumps)

    run_simulation(dut, [gen()])
    assert out["s_holdover"] == S0 + 3
    assert out["s_jump"] == S0 + 3 + 5 + 1  # The GPS decode wins.
    assert out["jumps"] == 1

def test_vrt_gps_time_rate_change_drops_rate_ok():
    dut = GPSTimeDUT()
    out = {}

    def gen():
        for k in range(3):
            yield from drive_pps(dut, k)
        out["before"] = (yield dut.time.rate_ok)
        # The sample rate changes: the next second is 2x the cycles.
        yield dut.pps_cycles.eq(pps_cycles(2) + 2*N_RATE)
        yield dut.pending.eq(1)
        yield dut.epoch.eq(S0 + 2)
        yield dut.pps.eq(1)
        yield
        yield dut.pps.eq(0)
        yield dut.pending.eq(0)
        for _ in range(120):
            yield
        out["after"] = (yield dut.time.rate_ok)
        out["n"] = (yield dut.time.n)

    run_simulation(dut, [gen()])
    assert out["before"] == 1
    assert out["after"] == 0
    assert out["n"] == 2*N_RATE

# Inserter + VRT framer ----------------------------------------------------------------------------

class VRTChain(Module):
    def __init__(self):
        self.pps        = Signal()
        self.pps_cycles = Signal(64)
        self.pending    = Signal()
        self.epoch      = Signal(40)
        time = VRTGPSTime(self.pps, self.pps_cycles, self.pending, self.epoch,
            settle_cycles=4, with_csr=False)
        self.submodules.ins = ins = HeaderInserterExtractor(mode="inserter", data_width=64,
            with_csr=False, with_gain_tag=True, gain_tag_fifo_depth=64, with_sink_timestamp=True)
        self.submodules.vrt = vrt = VRTRXFramer(time, with_csr=False)
        self.time = time
        self.comb += [
            ins.source.connect(vrt.sink),
            ins.sink_stamp.eq(vrt.enable),
            vrt.frame_cycles.eq(ins.frame_cycles),
            vrt.reset.eq(ins.reset),
        ]

def run_chain(frames, stamps, W, enable=True, item16=True, sink_gaps=0.3, source_stalls=0.3, seed=1):
    dut = VRTChain()
    rng = random.Random(seed)
    out = []

    def gen():
        yield dut.ins.enable.eq(1)
        yield dut.ins.header_enable.eq(1)
        yield dut.ins.frame_cycles.eq(W)
        yield dut.ins.header.eq(0x5aa5_5aa5_5aa5_5aa5)
        yield dut.vrt.enable.eq(int(enable))
        yield dut.vrt.item16.eq(int(item16))
        yield dut.vrt.stream_id.eq(0x1234_5678)
        for k in range(4):
            yield from drive_pps(dut, k)
        for frame, stamp0 in zip(frames, stamps):
            for i, data in enumerate(frame):
                while rng.random() < sink_gaps:
                    yield dut.ins.sink.valid.eq(0)
                    yield
                yield dut.ins.sink.valid.eq(1)
                yield dut.ins.sink.data.eq(data)
                yield dut.ins.sink.gain.eq(0x100)
                yield dut.ins.sink.timestamp.eq(stamp0 + 4*i)
                yield
                while not (yield dut.ins.sink.ready):
                    yield
        yield dut.ins.sink.valid.eq(0)
        for _ in range(len(frames)*(W + 200) + 400):
            yield

    def ready():
        while True:
            yield dut.vrt.source.ready.eq(int(rng.random() >= source_stalls))
            yield
    ready = passive(ready)

    def mon():
        while True:
            if (yield dut.vrt.source.valid) and (yield dut.vrt.source.ready):
                out.append(((yield dut.vrt.source.data), (yield dut.vrt.source.first),
                            (yield dut.vrt.source.last)))
            yield
    mon = passive(mon)

    run_simulation(dut, [gen(), ready(), mon()])
    return out

def make_frames(n, W, gap_at=None, gap=40, rng=None):
    rng = rng or random.Random(7)
    frames = [[rng.getrandbits(64) for _ in range(W)] for _ in range(n)]
    # Frames straddle PPS 3: the first two are stamped in second S0 + 2.
    stamps, t = [], pps_cycles(3) - 2*4*W - 8
    for f in range(n):
        if f == gap_at:
            t += gap
        stamps.append(t)
        t += 4*W
    return frames, stamps

def test_vrt_packets_layout_time_and_trailer():
    W = 6
    frames, stamps = make_frames(8, W, gap_at=4)
    out = run_chain(frames, stamps, W)
    assert len(out) == len(frames)*(W + 4), f"{len(out)} words for {len(frames)} packets"
    records = [(pps_cycles(2), S0 + 2), (pps_cycles(3), S0 + 3)]
    for f, frame in enumerate(frames):
        pkt = out[f*(W + 4):(f + 1)*(W + 4)]
        assert pkt[0][1] == 1 and pkt[-1][2] == 1
        assert all(w[1] == 0 for w in pkt[1:]) and all(w[2] == 0 for w in pkt[:-1])
        mem = []
        for w, _, _ in pkt:
            mem += [w & 0xffffffff, w >> 32]
        v = [bswap32(x) for x in mem]
        assert len(v) == 2*W + 8
        hdr = v[0]
        assert hdr >> 28 == 1                      # Signal data with stream ID.
        assert (hdr >> 27) & 1 == 1                # Class ID.
        assert (hdr >> 26) & 1 == 1                # Trailer.
        assert (hdr >> 24) & 3 == 0
        assert (hdr >> 22) & 3 == 1                # TSI UTC.
        assert (hdr >> 20) & 3 == 2                # TSF real-time.
        assert (hdr >> 16) & 0xf == f % 16
        assert hdr & 0xffff == 2*W + 8
        assert v[1] == 0x1234_5678
        assert v[2] == DS_VRT_OUI
        assert v[3] == (DS_VRT_INFO_CLASS_M2SDR << 16) | DS_VRT_PACKET_CLASS_SC16
        tsi, tsf, cal = model_time(stamps[f], records, N_RATE)
        assert v[4] == tsi, f"frame {f}: TSI {v[4]} != {tsi}"
        assert (v[5] << 32) | v[6] == tsf, f"frame {f}: TSF {(v[5] << 32) | v[6]} != {tsf}"
        samples = []
        for word in frame:
            samples += [word & 0xffffffff, word >> 32]
        want = [((s & 0xffff) << 16) | (s >> 16) for s in samples] # I << 16 | Q.
        assert v[7:7 + 2*W] == want, f"frame {f} payload"
        trailer = v[-1]
        assert (trailer >> 20) & 0xfff == 0b1110_0001_0000  # Enables: cal, valid, lock, loss.
        assert (trailer >> 19) & 1 == int(cal)
        assert (trailer >> 18) & 1 == 1
        assert (trailer >> 17) & 1 == 1
        assert (trailer >> 12) & 1 == int(f == 4), f"frame {f}: loss flag"
        assert trailer & 0xff == 0
    # The frames straddle PPS 3: frames 0-2 start before it (frame 2 at C3 - 8), the rest after.
    assert [bswap32(out[f*(W + 4) + 2][0] & 0xffffffff) for f in range(len(frames))] == \
        [S0 + 2]*3 + [S0 + 3]*5

def test_vrt_sc8_payload_is_not_swapped():
    W = 4
    frames, stamps = make_frames(3, W)
    out = run_chain(frames, stamps, W, item16=False, sink_gaps=0.0, source_stalls=0.0)
    for f, frame in enumerate(frames):
        pkt = out[f*(W + 4):(f + 1)*(W + 4)]
        mem = []
        for w, _, _ in pkt:
            mem += [w & 0xffffffff, w >> 32]
        samples = []
        for word in frame:
            samples += [word & 0xffffffff, word >> 32]
        assert mem[7:7 + 2*W] == samples # Bytes as streamed.

def test_vrt_disabled_passes_legacy_frames():
    W = 5
    frames, stamps = make_frames(3, W)
    out = run_chain(frames, stamps, W, enable=False)
    # Legacy: header word, ns timestamp word (the inserter's timestamp input, 0 here), payload.
    assert len(out) >= 3*(W + 2)
    for f, frame in enumerate(frames):
        pkt = out[f*(W + 2):(f + 1)*(W + 2)]
        assert pkt[0][1] == 1 and pkt[0][0] == 0x5aa5_5aa5_5aa5_5aa5
        assert [w for w, _, _ in pkt[2:]] == frame

def test_inserter_sink_stamp_is_first_word_stamp():
    W = 7
    frames, stamps = make_frames(4, W)
    # Through the chain with the framer enabled the TSI/TSF already depend on it; check the raw
    # inserter output too.
    dut = HeaderInserterExtractor(mode="inserter", data_width=64, with_csr=False,
        with_gain_tag=True, gain_tag_fifo_depth=64, with_sink_timestamp=True)
    out = []

    def gen():
        yield dut.enable.eq(1)
        yield dut.header_enable.eq(1)
        yield dut.frame_cycles.eq(W)
        yield dut.sink_stamp.eq(1)
        yield dut.timestamp.eq(0xdead)
        yield dut.rx_offset.eq(3)  # Not applied to sink stamps.
        yield dut.source.ready.eq(1)
        for frame, t0 in zip(frames, stamps):
            for i, data in enumerate(frame):
                yield dut.sink.valid.eq(1)
                yield dut.sink.data.eq(data)
                yield dut.sink.timestamp.eq(t0 + 4*i)
                yield
                while not (yield dut.sink.ready):
                    yield
        yield dut.sink.valid.eq(0)
        for _ in range(200):
            yield

    def mon():
        while True:
            if (yield dut.source.valid) and (yield dut.source.ready):
                out.append((yield dut.source.data))
            yield
    mon = passive(mon)

    run_simulation(dut, [gen(), mon()])
    got = [out[f*(W + 2) + 1] for f in range(len(frames))]
    assert got == stamps
