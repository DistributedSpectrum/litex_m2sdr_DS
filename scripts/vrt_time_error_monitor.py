#!/usr/bin/env python3
"""Live real-time UTC error monitor for M2SDR VITA 49.2 RX (reads 32-byte header records from a
pipe written by `m2sdr_util vrt-check N headers FIFO`; stores nothing but per-second metrics).

For each GPS second s the FPGA converts cycles to ps with the previous second's length, so its
error grows linearly through s. Once s+1 is seen, s's real length is known (it is what s+1 was
converted with), and the error of a packet at TSF in s is TSF * (1 - slope[s+1]/slope[s]).
Packets near the end of s that the FPGA mapped back from the next PPS (stamped before it, framed
after it) show as one step off by whole cycles; they are excluded from the slope and carry
~no error. Per second we record: end-of-second error (the worst), the size of that tail step,
cycles per second, packet gaps.
"""
import json
import sys
import time

import numpy as np

PS = 10**12
SPP = 1020
src, out_path = sys.argv[1], sys.argv[2]
f = open(src, "rb", buffering=0)
cur_s, cur = None, []           # current second's (count, tsf) rows
prev = None                     # finished second awaiting the next: dict
rows, gaps, nonvrt, uncal, loss, last_cnt = [], 0, 0, 0, 0, None
t_start = time.time()


def finish(s, tsf):
    tsf = np.asarray(tsf, dtype=np.float64)
    st = np.diff(tsf)
    med = np.median(st)
    k = np.rint(st / med)                       # packets per step (>1 where the host dropped some)
    dev = st - k * med
    tail = np.nonzero(np.abs(dev) > 2000)[0]    # the step onto packets mapped from the next PPS
    last_old = tail[-1] if tail.size else len(tsf) - 1
    n_pk = np.sum(k[:last_old])
    slope = (tsf[last_old] - tsf[0]) / n_pk if n_pk else med
    return dict(sec=int(s), slope=slope, last_old_tsf=float(tsf[last_old]),
                tail_step_ps=float(dev[tail[-1]]) if tail.size else 0.0, tail_tsf=float(tsf[tail[-1] + 1]) if tail.size else None,
                packets=int(len(tsf)), host_dropped=int(np.sum(k) - len(st)))


buf = b""
while True:
    chunk = f.read(32 * 4096)
    if not chunk:
        break
    buf += chunk
    n = len(buf) // 32
    a = np.frombuffer(buf[: n * 32], dtype=">u4").reshape(n, 8)
    buf = buf[n * 32:]
    hdr = a[:, 0]
    ok = (hdr >> 28) == 1
    nonvrt += int(np.count_nonzero(~ok))
    a = a[ok]
    cnt = ((a[:, 0] >> 16) & 15).astype(int)
    if last_cnt is not None and len(cnt):
        gaps += int(((cnt[0] - last_cnt) & 15) != 1)
    gaps += int(np.count_nonzero((np.diff(cnt) & 15) != 1))
    if len(cnt):
        last_cnt = cnt[-1]
    tr = a[:, 7]
    uncal += int(np.count_nonzero(((tr >> 19) & 1) == 0))
    loss += int(np.count_nonzero((tr >> 12) & 1))
    tsi = a[:, 4].astype(np.int64)
    tsf = (a[:, 5].astype(np.int64) << 32) | a[:, 6].astype(np.int64)
    for s in np.unique(tsi):
        part = tsf[tsi == s]
        if cur_s is None:
            cur_s = s
        if s != cur_s:
            done = finish(cur_s, cur) if len(cur) > 1000 else None
            if prev is not None and done is not None and done["sec"] == prev["sec"] + 1:
                ratio = done["slope"] / prev["slope"]          # N[s-1]/N[s] for second prev
                e_end = prev["last_old_tsf"] * (1 - ratio) / 1000.0  # ns
                rows.append(dict(sec=prev["sec"], err_end_ns=e_end,
                                 cycles_per_s=4 * SPP * PS / done["slope"],
                                 tail_step_ns=prev["tail_step_ps"] / 1000.0,
                                 tail_age_us=(PS - prev["tail_tsf"]) / 1e6 if prev["tail_tsf"] else 0.0,
                                 packets=prev["packets"], host_dropped=prev["host_dropped"]))
                if len(rows) % 60 == 0:
                    e = np.array([r["err_end_ns"] for r in rows])
                    print(f"{len(rows)} s: worst {np.abs(e).max():.1f} ns, rms(end) {np.sqrt(np.mean(e**2)):.1f} ns, gaps {gaps}, uncal {uncal}", flush=True)
            prev = done
            cur_s, cur = s, []
        cur.extend(part.tolist())

json.dump(dict(rows=rows, gaps=gaps, nonvrt=nonvrt, uncal=uncal, loss=loss, wall_s=time.time() - t_start), open(out_path, "w"))
print("done", len(rows), "seconds")
