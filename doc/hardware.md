# Hardware Reference

Board-level reference for LiteX-M2SDR: M.2 keying, I/O voltage levels, sideband signal routing,
PPS input selection and the user LED. For the AD9361 and SI5351 datasheets, see
[`doc/ad9361/`](ad9361/) and [`doc/si5351/`](si5351/).

## M.2 Keying / GPIO Voltage Levels

LiteX-M2SDR is an **M.2 2280 Key M** module. Use it with M-keyed PCIe M.2 slots, carriers, or compatible adapters.

LiteX-M2SDR does **not** use a single M.2 I/O voltage:
- FPGA banks **13/14/15/16** on the SDR are powered at **3.3V**.
- FPGA banks **34/35** on the SDR are powered at **1.8V**.
- The general-purpose sideband signals routed directly from the M.2 connector to the FPGA on LiteX-M2SDR (`PPS`, `Synchro_GPIO`, `PERST#`, optional `PEWAKE#`, `SUSCLK`, `PEDET`) sit on **3.3V FPGA banks on the SDR side**.
- The M.2 `SMB_CLK` / `SMB_DATA` pins are a special case: on LiteX-M2SDR r02 they reach the FPGA bank-16 pins through optional resistors `R82` / `R83`, which are **not mounted by default**.
- PCIe lanes and the PCIe reference clock are transceiver signals, not single-ended 1.8V/3.3V GPIOs.

Additional notes:
- M.2 pin **44** (`ALERT#` / `SMB_ALERT#`) is currently **not routed to the FPGA** on LiteX-M2SDR r02.
- M.2 pin **52** (`CLKREQ#`) is pulled up to `3V3_PCIe` and is **not** routed to the FPGA.
- M.2 pin **10** (`LED#`) is **not connected** on the FPGA side.
- The dedicated FPGA JTAG/config pins and the Acorn JTAG header are separate **3.3V** JTAG paths.
- When discussing M.2 sideband voltages, distinguish the **FPGA bank voltage on the SDR** from the **connector-side voltage expected by a host/baseboard**. For example, the Acorn baseboard implements the M.2 SMBus pins as a **1.8V SMBus domain** with translation to **3.3V** for the SFP modules.

| Signal | Connector Location | FPGA Pin | Bank | Voltage On SDR Side | Notes |
|--------|--------------------|----------|------|---------------------|-------|
| `GPIO0` | `TP1` | `E22` | 16 | 3.3V | General-purpose test point (`FPGA_GPIO0`). |
| `GPIO1` | `TP2` | `D22` | 16 | 3.3V | General-purpose test point (`FPGA_GPIO1`). |
| `PPS_IN` | M.2 pin 22 (`NC22`) | `K18` | 15 | 3.3V | Routed to the FPGA. |
| `PPS_OUT` | M.2 pin 24 (`NC24`) | `Y18` | 14 | 3.3V | Routed to the FPGA. |
| `Synchro_GPIO1` | M.2 pin 28 (`NC28`) | `A19` | 16 | 3.3V | Routed to the FPGA. |
| `Synchro_GPIO2` | M.2 pin 30 (`NC30`) | `A18` | 16 | 3.3V | Routed to the FPGA. |
| `Synchro_GPIO3` | M.2 pin 32 (`NC32`) | `A21` | 16 | 3.3V | Routed to the FPGA. |
| `Synchro_GPIO4` | M.2 pin 34 (`NC34`) | `A20` | 16 | 3.3V | Routed to the FPGA. |
| `Synchro_GPIO5` | M.2 pin 36 (`NC36`) | `B20` | 16 | 3.3V | Routed to the FPGA. |
| `SMB_CLK` | M.2 pin 40 | `A13` | 16 | 3.3V FPGA bank on SDR | Optional path through `R82`, not mounted by default; connector-level SMBus compatibility depends on the host/baseboard. |
| `SMB_DATA` | M.2 pin 42 | `A14` | 16 | 3.3V FPGA bank on SDR | Optional path through `R83`, not mounted by default; connector-level SMBus compatibility depends on the host/baseboard. |
| `ALERT#` / `SMB_ALERT#` | M.2 pin 44 | - | - | Host-defined sideband | Not routed to the FPGA on LiteX-M2SDR r02. |
| `PERST#` | M.2 pin 50 | `A15` | 16 | 3.3V | Routed to the FPGA. |
| `CLKREQ#` | M.2 pin 52 | - | - | 3.3V | Pulled up to `3V3_PCIe` with `R59`; not routed to the FPGA. |
| `PEWAKE#` | M.2 pin 54 | `B16` | 16 | 3.3V | Optional path through `R88`, not mounted by default. |
| `SUSCLK` | M.2 pin 68 | `B17` | 16 | 3.3V | Routed through `R84` (0R). |
| `PEDET` / `PRESENT` | M.2 pin 69 | `A16` | 16 | 3.3V | Routed through `R85` (0R). |
| `LED#` | M.2 pin 10 | - | - | Host-defined sideband | Not connected on LiteX-M2SDR. |

## External PPS Input

The default PPS input is M.2 pin 22 (`PPS_IN`). For easier wiring, the input can instead be selected from test point TP1 or TP2 with `--pps-input=tp1` or `--pps-input=tp2`; the default is `--pps-input=m2`. For example:

```sh
./litex_m2sdr.py --pps-input=tp1 --build
```

TP1 and TP2 are general-purpose test points on FPGA pins E22 and D22. The selected input is synchronized to the system clock, with rising edges reported through the `pps_in` CSRs (`status.level`, `status.pulse`, and `count`). A TP1/TP2 PPS selection uses those pins instead of the regular GPIO feature, so it cannot be combined with `--with-gpio`. All three inputs require a ground-referenced 3.3V logic PPS signal; do not apply 5V. For M.2 pin 22, use a carrier or adapter that actually routes the otherwise NC pin.

Each rising edge also latches the board time into the `pps_in_time` CSR (ns). With `--with-rfic-rx-timestamp`, the same edge latches the RX timestamp counter (rfic_clk cycles) into `pps_in_rfic_cycles`, which maps sample times onto the PPS second; the difference between two consecutive latches is the rfic_clk frequency against the PPS reference. Both latches see the edge 2 cycles after the pin in their own clock domain (MultiReg), so they carry a fixed offset plus up to one cycle of sampling uncertainty (8 ns sys, ~4 ns rfic).

`--pps-forward=m2` copies the PPS input straight to M.2 pin 24 (`PPS_OUT`) (input buffer to output buffer, no clock), for example to also feed a host PPS GPIO. It drives pin 24, so it combines with any PPS input. The output is 3.3V: check the receiving GPIO's voltage first.

```sh
./litex_m2sdr.py --pps-input=m2  --pps-forward=m2  --with-rfic-rx-timestamp --build # M.2 pin 22 in, pin 24 out.
```

## GPS Time Input (M.2 Breakout)

The M.2 breakout carries a Gateworks GW16143 (u-blox ZED-F9P) to the SDR: GPS UART1 TX on `Synchro_GPIO2` (M.2 pin 30, `A18`), GPS RX on `Synchro_GPIO3` (pin 32, `A21`), and the timepulse on `PPS_IN` (pin 22, `K18`). All are 3.3V.

`--with-gps` adds the GPS time core (`gateware/gps.py`). It decodes UBX-NAV-TIMEUTC (Fletcher checksum, validUTC flag) into a UTC second, qualifies the PPS (8-cycle glitch filter, 0.9 s refractory window after each accepted edge), and can load the board time with `(S + 1) * 1e9 + sync_offset` ns on the PPS that starts second `S + 1`. RX header timestamps and timed TX then run on GPS UTC. It is off by default because pins 28 to 36 are only safe to drive with the breakout fitted. `--gps-rx-only` builds the core with inputs only (GPS UART RX on pin 30 plus `PPS_IN`) and drives no breakout pin, so that image is safe to load without the breakout. The F9P is provisioned over USB anyway.

```sh
./litex_m2sdr.py --variant=m2 --with-pcie --pcie-lanes=4 --with-gps --pps-forward=m2 --build
```

Provision the F9P over its USB port first: NAV-TIMEUTC on UART1 at 115200 baud (the gateware default, `m2sdr_gps_set_baudrate()` changes it) and the timepulse on the UTC top of the second. Software control is in libm2sdr: `m2sdr_gps_get_status()`, `m2sdr_gps_set_sync()` (off, every PPS, or once), `m2sdr_gps_set_sync_offset()`. `pps_time_ns` (board time latched on every qualified PPS, before any sync) measures the board clock against GPS; `m2sdr_set_refclk_ppm()` trims it.

**PPS bypass.** `m2sdr_gps_set_pps_bypass(dev, true)` (or `m2sdr_util gps-pps-bypass on`) makes the GPS core ignore the PPS pin: no PPS is qualified, latched, counted or used to sync, so the board time free-runs while UBX decoding continues. Use it when the PPS line is missing, noisy or not trusted. It is off after power-up or a reload, survives re-opening the device, and shows in `gps-status`. The `pps_in` CSRs keep watching the pin, so you can still see whether edges arrive. The bladeRF_DS gps_uart image (FPGA v0.19.1) has the same switch (`bladerf_set_gps_pps_bypass()`, `bladeRF-cli set gps_pps_bypass 1`).

## M.2 Breakout GPIO

`--with-m2-gpio` makes every breakout pin a host-controlled tristate GPIO (`gateware/gpio.py` `M2BreakoutGPIO`). It needs `--pps-input=m2` (the default with `--with-gps`) and replaces `--pps-forward`. All pins are 3.3V, behind the carrier's 33 ohm series resistors.

| Pin | M.2 | FPGA | Breakout | Function mode |
|---|---|---|---|---|
| `pps_in` | 22 | K18 | J3.3, GPS timepulse | (none) |
| `pps_out` | 24 | Y18 | J4.1, to the Jetson | Forward `PPS_IN` |
| `gpio1` | 28 | A19 | J3.2 GPS EXTINT, J4.5 (330 ohm) | (none) |
| `gpio2` | 30 | A18 | J7.3, GPS UART TX into the FPGA | (none) |
| `gpio3` | 32 | A21 | J7.2, FPGA to GPS UART RX | GPS UART TX (idle high) |
| `gpio4` | 34 | A20 | J5.5, spare | (none) |
| `gpio5` | 36 | B20 | J5.3, spare | (none) |

Every pin is an input (high-Z) after power-up or a reload, so the image is safe on a carrier without the breakout. The level of each pin can always be read. `low` and `high` make the FPGA drive the pin. `function` hands an output pin to the gateware. The PPS and GPS UART receivers watch `pps_in` and `gpio2` in every mode. Do not drive `pps_in`, `gpio1` or `gpio2` while the GPS cable is plugged in: the GPS card drives them too.

```sh
./m2sdr_util m2-gpio                 # Mode and level of every pin.
./m2sdr_util m2-gpio gpio4 high      # Drive J5.5 high.
./m2sdr_util m2-gpio gpio4 low
./m2sdr_util m2-gpio pps_out function   # Forward the GPS PPS to the Jetson.
./m2sdr_util m2-gpio gpio4 input     # Release the pin.
```

libm2sdr: `m2sdr_m2_gpio_set(dev, pin, mode)`, `m2sdr_m2_gpio_get()`, capability `M2SDR_FEATURE_M2_GPIO`.

## VITA 49.2 RX with GPS UTC Time

`--with-rx-vrt` (needs `--with-pcie --with-gps` and the RX gain tag) can format every RX DMA buffer as one VITA 49.2 signal data packet (`gateware/vrt.py`). It is off after power-up, so the legacy 16-byte header stays the default. `m2sdr_set_rx_vrt()` or `m2sdr_util vrt-enable on` turns it on. The RX header must also be enabled.

Each 8192-byte buffer is one packet of 2048 big-endian 32-bit words:

| Word | Content |
|---|---|
| 0 | Header: type 1 (signal data with stream ID), class ID, trailer, TSI = UTC, TSF = real-time picoseconds, 4-bit packet count, size 2048 |
| 1 | Stream ID (`m2sdr_set_rx_vrt()`) |
| 2-3 | Class ID: OUI (placeholder `0xD2D500`), information class `0x0001`, packet class (`0x0001` sc16, `0x0002` sc8, `\| 0x0100` for 2T2R) |
| 4 | TSI: UTC seconds of the first sample |
| 5-6 | TSF: picoseconds into that second |
| 7-2046 | Payload: 2040 samples, `I << 16 \| Q` per sc16 sample (A/B interleaved in 2T2R) |
| 2047 | Trailer: Calibrated Time, Valid Data, Reference Lock, Sample Loss |

**How the time is made.** The time comes from the GPS inputs alone. It does not use the board ns clock, the host, or `m2sdr_gps_set_sync()`.

1. Each RX word carries a count of AD9361 data clock (`rfic_clk`) cycles, taken where the sample enters the FPGA.
2. On each qualified GPS PPS the gateware latches that counter (`C`). It gives the PPS a UTC second `S`: the decoded NAV-TIMEUTC second + 1 when a fresh decode is waiting (the GPS sends the second that just began, before the next PPS), else the previous `S + 1`.
3. The difference between two PPS latches is the measured cycles per GPS second, `N`. From `N` the gateware computes a picosecond period in fixed point (`2^32 * 1e12 / N`).
4. For the first sample of a packet stamped `t`: `q, r = divmod(t - C, N)`, `TSI = S + q`, `TSF = round(r * period)`.

So the TSF is exact to the sample clock as measured against GPS, with no drift between PPS edges. The gateware keeps the last two PPS records, so a packet stamped just before a PPS still gets the previous second.

**Trailer flags.**
- **Calibrated Time** needs three things: a UTC second decoded from the GPS, two GPS seconds whose cycle counts agree within 1/4096, and the packet within two seconds of a PPS.
- **Reference Lock** is the same without the UTC condition.
- **Sample Loss** is set when the packet starts later than the shortest packet spacing seen so far, which means samples were dropped where they enter the fabric.

After a sample rate change the time is uncalibrated for about two seconds, until two PPS confirm the new rate.

**Fixed offsets (calibrate per rate and filter setup).** The stamp is taken where a sample enters the FPGA, after the AD9361 receive chain (ADC, half-band decimators, FIR). So the time is late by that chain's group delay, which depends on the sample rate and FIR setup and reaches several µs at low rates. The PPS latch adds a much smaller delay in the other direction, a few `rfic_clk` cycles. Measure the net offset once per rate and filter setup, for example with an RF pulse triggered from the PPS. Then set it with `m2sdr_set_rx_vrt_offset(dev, cycles)`: the gateware subtracts that many `rfic_clk` cycles from every stamp before converting it.

```sh
./litex_m2sdr.py --variant=m2 --with-pcie --pcie-lanes=4 --pcie-dma-table-depth=2048 --with-gps --with-m2-gpio --with-rx-vrt --build
./m2sdr_rf ...                       # Configure the RF as usual.
./m2sdr_util vrt-status              # GPS time: UTC valid, rate, PPS records.
./m2sdr_util vrt-check 4000 verbose  # Stream packets and compare their time with the host clock.
./m2sdr_record --enable-header capture.vrt 64M   # (after vrt-enable on) raw packets to a file.
```

libm2sdr: `m2sdr_set_rx_vrt()`, `m2sdr_get_rx_vrt_status()`, `m2sdr_set_rx_vrt_offset()` (cycles subtracted from each stamp: the calibrated receive chain delay, see above), `m2sdr_vrt_parse()`, `m2sdr_vrt_payload_to_sc16()`, capability `M2SDR_FEATURE_RX_VRT`. Stream with `rx_header_enable = true` and `rx_strip_header = false`, and read whole buffers. The legacy header timestamp parser does not apply to VRT buffers.

## Gateware Version

The capability block reports the gateware release, the litex_m2sdr commit it was built from (with a dirty flag), and the build time: `m2sdr_get_gateware_version()`, `m2sdr_util info` ("Gateware Version"), and the ds service log. Releases start at v1.1.0 (`GATEWARE_VERSION` in `gateware/capability.py`). Every change bumps the patch number only. Compare versions as integers with `M2SDR_GATEWARE_VERSION(major, minor, patch)`. Images built before the register existed report `known = false`; their build date is still in the SoC identifier.

## User LED Behavior

The board exposes a single monochrome `user_led`, so the gateware uses it as a layered status indicator rather than a simple on/off flag:

- **Not ready yet**: double-heartbeat while time is still invalid or while an enabled PCIe/Ethernet transport is not ready.
  PCIe becomes ready when the link is up and DMA/PPS synchronization is established; Ethernet becomes ready when the link is up.
- **Idle / ready state**: gentle low-amplitude breathing.
- **PPS event**: short bright accent pulse over the base animation.
- **RF or Ethernet RX/TX activity**: bright accent pulse.

When PCIe is not enabled in the build, the PCIe-specific states are naturally skipped and the LED falls back to the generic timing/activity behavior.
