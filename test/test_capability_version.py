#
# This file is part of LiteX-M2SDR.
#
# SPDX-License-Identifier: BSD-2-Clause

# DS registers (gateware version, build info, gain tag) and feature bits: values, and locations that
# upstream LiteX-M2SDR does not use.

import importlib.util
import os
import re

from migen import *

from litex_m2sdr.gateware.capability import Capability, DSRegisters, GATEWARE_VERSION, gateware_version_word

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")

def make_capability(**kw):
    return Capability(api_version_str="1.0",
        pcie_enabled=True, pcie_speed="gen2", pcie_lanes=4, pcie_ptm=False,
        eth_enabled=False, eth_speed="1000basex", eth_ptp=False, eth_ptp_rfic_clock=False,
        sata_enabled=False, sata_gen="gen2", sata_mode="read+write",
        gpio_enabled=False, wr_enabled=False, timed_tx=True,
        variant="m2", jtagbone=False, eth_sfp=0, wr_sfp=0, **kw)

def test_version_word_packing():
    assert gateware_version_word("1.1.0") == 0x010100
    assert gateware_version_word("1.1.7") == 0x010107
    assert gateware_version_word("2.0.255") == 0x0200ff
    # Patch bumps keep integer ordering.
    assert gateware_version_word("1.1.9") < gateware_version_word("1.1.10") < gateware_version_word("1.2.0")

def test_version_csrs_read_back():
    cap = DSRegisters(git_hash=0x1234abcd, git_dirty=True, build_time=1794847903)
    st = {}

    def gen():
        st["version"] = (yield cap._gateware_version.status)
        st["major"]   = (yield cap._gateware_version.fields.major)
        st["minor"]   = (yield cap._gateware_version.fields.minor)
        st["patch"]   = (yield cap._gateware_version.fields.patch)
        st["hash"]    = (yield cap._git_hash.status)
        st["dirty"]   = (yield cap._build_info.fields.git_dirty)
        st["time"]    = (yield cap._build_time.status)

    run_simulation(cap, gen())
    major, minor, patch = map(int, GATEWARE_VERSION.split("."))
    assert st["version"] == gateware_version_word(GATEWARE_VERSION)
    assert (st["major"], st["minor"], st["patch"]) == (major, minor, patch)
    assert st["hash"] == 0x1234abcd and st["dirty"] == 1 and st["time"] == 1794847903

def test_capability_only_has_the_upstream_csrs():
    # Upstream LiteX-M2SDR appends its own registers after these six.
    names = [c.name for c in make_capability().get_csrs()]
    assert names == ["api_version", "features", "pcie_config", "eth_config", "sata_config", "board_info"]

def test_ds_csrs_only_grow():
    # Software hard-codes these positions.
    names = [c.name for c in DSRegisters().get_csrs()]
    assert names[:6] == ["gateware_version", "git_hash", "build_info", "build_time",
        "rx_gain_tag", "rx_gain_tag_status"]

def test_ds_feature_bits_are_out_of_the_upstream_range():
    offsets = {f.name: f.offset for f in make_capability()._features.fields.fields}
    ds = {n: offsets.pop(n) for n in ("rx_gain_tag", "gps", "m2_gpio", "rx_vrt")}
    assert ds == {"rx_gain_tag": 24, "gps": 25, "m2_gpio": 26, "rx_vrt": 27}
    assert max(offsets.values()) < 24

def load_base_soc():
    # The script has the name of the package: load it by path.
    spec   = importlib.util.spec_from_file_location("litex_m2sdr_soc", os.path.join(ROOT, "litex_m2sdr.py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.BaseSoC

def test_ds_csr_locations_are_free_upstream():
    BaseSoC = load_base_soc()
    # Upstream: SoC 0-44, boards 50-56 and 60-63, extra PCIe DMA channels 57-59.
    csr_map = BaseSoC.csr_map
    assert {n: csr_map[n] for n in ("pps_in", "vrt_rx", "ds", "gps", "m2_gpio")} == {
        "pps_in": 45, "vrt_rx": 46, "ds": 47, "gps": 48, "m2_gpio": 49}
    assert len(set(csr_map.values())) == len(csr_map)

def test_kernel_header_matches_the_soc():
    BaseSoC = load_base_soc()
    path = os.path.join(ROOT, "litex_m2sdr", "software", "kernel", "csr.h")
    with open(path) as f:
        defines = dict(re.findall(r"#define (CSR_\w+) (\w+)", f.read()))
    for name in ("vrt_rx", "ds", "gps", "m2_gpio"):
        assert int(defines[f"CSR_{name.upper()}_BASE"].rstrip("L"), 16) == BaseSoC.csr_map[name]*0x800
    for n, csr in enumerate(DSRegisters().get_csrs()):
        addr = int(defines[f"CSR_DS_{csr.name.upper()}_ADDR"].rstrip("L"), 16)
        assert addr == BaseSoC.csr_map["ds"]*0x800 + 4*n
    for field in make_capability()._features.fields.fields:
        assert int(defines[f"CSR_CAPABILITY_FEATURES_{field.name.upper()}_OFFSET"]) == field.offset
