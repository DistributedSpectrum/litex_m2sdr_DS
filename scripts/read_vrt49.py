#!/usr/bin/env python3
"""Read LiteX-M2SDR VITA 49.2 RX captures (m2sdr_util vrt-check ... FILE).

A capture is a plain concatenation of VITA 49.2 signal-data packets, one per 8 KiB DMA buffer,
every 32-bit word big-endian (network order), exactly as the FPGA produced them:

  word 0      header: type 1, C=1, T=1, TSI=1 (UTC), TSF=2 (real-time ps), 4-bit count, size 2048
  word 1      stream ID
  words 2-3   class ID (OUI 0xD2D500 placeholder; class 0x00010001 sc16 / 1 ch, |0x100 for 2 ch)
  word 4      TSI: UTC seconds (Unix epoch, from the GPS UBX-NAV-TIMEUTC message)
  words 5-6   TSF: picoseconds into that second of the packet's FIRST sample (upper word first)
  words 7-2046 payload, 2040 words: sc16, one I/Q sample per word (I = upper 16 bits, Q = lower,
              12-bit values sign-extended); with 2 channels the words alternate RX1, RX2
  word 2047   trailer: Calibrated Time (bit 19, enable 31), Valid Data (18/30),
              Reference Lock (17/29), Sample Loss (12/24)

A headers-only capture keeps words 0-6 and the trailer (32 bytes a packet).

Time of sample j (0-based, per channel) in packet k:
    utc_seconds = TSI[k]
    picoseconds = TSF[k] + j * sample_period_ps
where sample_period_ps is the board's real sample period, measured against the GPS PPS every
second. It is in the stream itself: (TSF[k+1] - TSF[k]) / samples_per_packet for two packets in the
same UTC second. read_vrt49() returns it per packet, and sample_times() applies it.

Usage:
    python3 read_vrt49.py CAPTURE.vrt --count 30000   # summary + checks of the first second
    python3 read_vrt49.py CAPTURE_headers.vrth --headers-only   # whole-capture checks
    python3 read_vrt49.py CAPTURE.vrt --sigmf OUT # write OUT.sigmf-data (ci16_le) + OUT.sigmf-meta
                                                  # per channel, datetime = UTC of the first sample
"""
import argparse
import datetime as dt
import json
import sys

import numpy as np

PKT_WORDS = 2048
HDR_WORDS = 7
PAYLOAD_WORDS = PKT_WORDS - HDR_WORDS - 1
PS = 10**12


def read_vrt49(path, headers_only=False, first=0, count=None):
    """Return a dict of numpy arrays, one row per packet.

    first/count select a packet range, so a slice of a 30 GB capture can be read without loading
    it all (packet k of a full capture and row k of its _headers.vrth file are the same packet).
    """
    words = 8 if headers_only else PKT_WORDS
    raw = np.memmap(path, dtype=">u4", mode="r")
    total = raw.size // words
    last = total if count is None else min(total, first + count)
    p = np.asarray(raw[first * words: last * words]).reshape(-1, words)
    n = p.shape[0]
    hdr = p[:, 0]
    if np.any(hdr >> 28 != 1) or np.any((hdr & 0xFFFF) != PKT_WORDS):
        bad = int(np.count_nonzero((hdr >> 28 != 1) | ((hdr & 0xFFFF) != PKT_WORDS)))
        raise ValueError(f"{bad} packets do not look like M2SDR VITA 49.2 packets")
    tsi = p[:, 4].astype(np.int64)
    tsf = (p[:, 5].astype(np.int64) << 32) | p[:, 6].astype(np.int64)
    trailer = p[:, -1]
    cls = p[:, 3]
    nch = 2 if (cls[0] & 0x100) else 1
    out = dict(
        first_packet=first,
        n_packets=n,
        n_channels=nch,
        samples_per_packet=PAYLOAD_WORDS // nch,
        header=hdr,
        stream_id=p[:, 1],
        class_oui=p[:, 2] & 0xFFFFFF,
        class_codes=cls,
        count=(hdr >> 16) & 0xF,
        tsi=tsi,
        tsf=tsf,
        calibrated=((trailer >> 19) & 1).astype(bool),
        valid=((trailer >> 18) & 1).astype(bool),
        ref_lock=((trailer >> 17) & 1).astype(bool),
        sample_loss=((trailer >> 12) & 1).astype(bool),
    )
    # Packet times as exact integer picoseconds since the first packet's UTC second (int64 ps since
    # 1970 would overflow, and a float64 of Unix seconds only resolves ~0.2 us).
    out["t_ps"] = (tsi - tsi[0]) * PS + tsf
    step = np.diff(out["t_ps"]).astype(np.float64)
    period = np.empty(n)
    period[:-1] = step / out["samples_per_packet"]
    period[-1] = period[-2] if n > 1 else np.nan
    out["sample_period_ps"] = period
    if not headers_only:
        pl = p[:, HDR_WORDS:HDR_WORDS + PAYLOAD_WORDS]
        i = (pl >> 16).astype(np.uint16).view(np.int16)
        q = (pl & 0xFFFF).astype(np.uint16).view(np.int16)
        iq = (i.astype(np.float32) + 1j * q.astype(np.float32)) / 2048.0
        out["iq"] = [iq[:, c::nch].reshape(-1) for c in range(nch)]  # per channel, all packets
    return out


def refine_times(d):
    """Replace the FPGA's real-time TSF with interpolated times (adds d["tsf_refined"]).

    In real time the FPGA converts rfic clock cycles to picoseconds with the length of the
    PREVIOUS GPS second (the current one is not over yet), so its error grows through each second
    by (this second's length - last second's length), a few cycles at most. Once the capture is
    over, each second's real length is known: it is what the next second's packets were converted
    with. Packets mapped from the PPS that began their second are rescaled by
    (next second's slope / this second's slope); the last few packets of a second that the FPGA
    already mapped back from the following PPS are left as they are (their error is negligible).
    The first and last seconds of a capture keep the real-time values.
    """
    tsi, tsf, spp = d["tsi"], d["tsf"].astype(np.float64), d["samples_per_packet"]
    out = tsf.copy()
    secs = np.unique(tsi)
    bounds = {s: (np.searchsorted(tsi, s), np.searchsorted(tsi, s, "right") - 1) for s in secs}

    def slope(s):
        a, b = bounds[s]
        # Use the first half of the second: never the packets mapped from the next PPS.
        m = a + (b - a) // 2
        return (tsf[m] - tsf[a]) / (m - a)

    for s in secs[1:-1]:
        if s + 1 not in bounds:
            continue
        a, b = bounds[s]
        sl, sl_next = slope(s), slope(s + 1)
        step = np.diff(tsf[a:b + 1])
        # Packets after a step that is off by more than half a ps-per-cycle * 1 cycle were mapped
        # from the next PPS: find the last such step.
        off = np.nonzero(np.abs(step - sl) > 2000)[0]
        last_old = a + off[-1] if off.size else b
        out[a:last_old + 1] = tsf[a:last_old + 1] * (sl_next / sl)
    d["tsf_refined"] = out
    return out


def sample_times(d, k, j):
    """UTC (integer second, picoseconds) of sample j in packet k."""
    ps = d["tsf"][k] + j * d["sample_period_ps"][k]
    sec = d["tsi"][k] + np.floor_divide(ps, PS)
    return sec, ps - (sec - d["tsi"][k]) * PS


def checks(d):
    cnt = d["count"].astype(int)
    gaps = int(np.count_nonzero((np.diff(cnt) & 0xF) != 1))
    step = np.diff(d["t_ps"])
    same_sec = np.diff(d["tsi"]) == 0
    return dict(
        packets=d["n_packets"], channels=d["n_channels"],
        first_utc=dt.datetime.fromtimestamp(int(d["tsi"][0]), dt.timezone.utc).isoformat(),
        first_tsf_ps=int(d["tsf"][0]),
        seconds=float(d["t_ps"][-1] - d["t_ps"][0]) / PS,
        count_gaps=gaps, sample_loss=int(d["sample_loss"].sum()),
        uncalibrated=int((~d["calibrated"]).sum()), unlocked=int((~d["ref_lock"]).sum()),
        packet_step_ps_min=int(step.min()), packet_step_ps_max=int(step.max()),
        sample_rate_hz=float(PS / np.median(d["sample_period_ps"])),
        within_second_step_spread_ps=int(step[same_sec].max() - step[same_sec].min()) if same_sec.any() else 0,
    )


def write_sigmf(d, base, center_hz=None):
    k0 = 0
    sec, ps = int(d["tsi"][k0]), int(d["tsf"][k0])
    stamp = dt.datetime.fromtimestamp(sec, dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%S")
    rate = PS / float(np.median(d["sample_period_ps"]))
    for c, iq in enumerate(d["iq"]):
        stem = f"{base}_rx{c + 1}"
        ci16 = np.empty(iq.size * 2, dtype="<i2")
        ci16[0::2] = np.round(iq.real * 2048)
        ci16[1::2] = np.round(iq.imag * 2048)
        ci16.tofile(stem + ".sigmf-data")
        meta = {
            "global": {"core:datatype": "ci16_le", "core:sample_rate": rate, "core:version": "1.0.0",
                       "core:hw": "LiteX-M2SDR (AD9361), VITA 49.2 RX, GPS UTC time",
                       "core:description": f"RX{c + 1}; 12-bit samples in 16 bits; time from GPS PPS + UBX"},
            "captures": [{"core:sample_start": 0,
                          "core:datetime": f"{stamp}.{ps:012d}Z",  # ps precision
                          **({"core:frequency": center_hz} if center_hz else {})}],
            "annotations": [],
        }
        with open(stem + ".sigmf-meta", "w") as f:
            json.dump(meta, f, indent=2)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("capture")
    ap.add_argument("--headers-only", action="store_true", help="file holds 32-byte header records")
    ap.add_argument("--sigmf", metavar="BASE", help="write SigMF files per channel")
    ap.add_argument("--center-hz", type=float)
    ap.add_argument("--first", type=int, default=0, help="first packet to read")
    ap.add_argument("--count", type=int, help="number of packets to read (default: all)")
    a = ap.parse_args()
    d = read_vrt49(a.capture, headers_only=a.headers_only, first=a.first, count=a.count)
    print(json.dumps(checks(d), indent=2))
    if a.sigmf:
        write_sigmf(d, a.sigmf, a.center_hz)


if __name__ == "__main__":
    sys.exit(main())
