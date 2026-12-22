/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "m2sdr.h"
#include "m2sdr_internal.h"
#include "../m2sdr_cli.h"
#include "../m2sdr_tool.h"

static int test_parse_identifier_invalid_ports(void)
{
    uint16_t port = 0;

    if (m2sdr_test_parse_identifier("eth:192.168.1.10:abc", &port) == 0)
        return -1;
    if (m2sdr_test_parse_identifier("eth:192.168.1.10:70000", &port) == 0)
        return -1;
    if (m2sdr_test_parse_identifier("eth::1234", &port) == 0)
        return -1;
    if (m2sdr_test_parse_identifier("eth:192.168.1.10:", &port) == 0)
        return -1;

    if (m2sdr_test_parse_identifier("eth:192.168.1.10:1234", &port) != 0)
        return -1;
    if (port != 1234)
        return -1;

    return 0;
}

static int test_parse_identifier_forms(void)
{
    uint16_t port = 1234;
    struct m2sdr_device_addr addr;

    if (m2sdr_test_parse_identifier(NULL, &port) != 0 || port != 1234)
        return -1;
    if (m2sdr_test_parse_identifier("pcie:/dev/m2sdr3", &port) != 0)
        return -1;
    if (m2sdr_test_parse_identifier("/dev/m2sdr2", &port) != 0)
        return -1;
    if (m2sdr_test_parse_identifier("eth:192.168.1.10:2345", &port) != 0 || port != 2345)
        return -1;
    port = 1234;
    if (m2sdr_test_parse_identifier("192.168.1.10:3456", &port) != 0 || port != 3456)
        return -1;

    if (m2sdr_resolve_device_identifier("pcie:/dev/m2sdr3", &addr) != M2SDR_ERR_OK)
        return -1;
    if (addr.transport != M2SDR_TRANSPORT_KIND_LITEPCIE)
        return -1;
    if (strcmp(addr.identifier, "pcie:/dev/m2sdr3") != 0 || strcmp(addr.path, "/dev/m2sdr3") != 0)
        return -1;

    if (m2sdr_resolve_device_identifier("192.168.1.10:3456", &addr) != M2SDR_ERR_OK)
        return -1;
    if (addr.transport != M2SDR_TRANSPORT_KIND_LITEETH)
        return -1;
    if (strcmp(addr.identifier, "eth:192.168.1.10:3456") != 0 || strcmp(addr.ip, "192.168.1.10") != 0)
        return -1;
    if (addr.port != 3456)
        return -1;

    return 0;
}

static int test_cli_device_selection(void)
{
    struct m2sdr_cli_device dev;

    m2sdr_cli_device_init(&dev);
    if (!m2sdr_cli_finalize_device(&dev))
        return -1;
#ifdef M2SDR_DEFAULT_TRANSPORT_LITEETH
    if (strcmp(m2sdr_cli_device_id(&dev), "eth:192.168.1.50:1234") != 0)
        return -1;
#else
    if (strcmp(m2sdr_cli_device_id(&dev), "pcie:/dev/m2sdr0") != 0)
        return -1;
    if (strcmp(m2sdr_cli_pcie_path(&dev), "/dev/m2sdr0") != 0)
        return -1;
#endif

    m2sdr_cli_device_init(&dev);
    if (m2sdr_cli_handle_device_option(&dev, 'i', "192.168.1.10") != 0)
        return -1;
    if (m2sdr_cli_handle_device_option(&dev, 'p', "2345") != 0)
        return -1;
    if (!m2sdr_cli_finalize_device(&dev))
        return -1;
    if (strcmp(m2sdr_cli_device_id(&dev), "eth:192.168.1.10:2345") != 0)
        return -1;

    m2sdr_cli_device_init(&dev);
    if (m2sdr_cli_handle_device_option(&dev, 'c', "2") != 0)
        return -1;
    if (!m2sdr_cli_finalize_device(&dev))
        return -1;
    if (strcmp(m2sdr_cli_device_id(&dev), "pcie:/dev/m2sdr2") != 0)
        return -1;

    m2sdr_cli_device_init(&dev);
    if (m2sdr_cli_set_device_id(&dev, "/dev/m2sdr3") != 0)
        return -1;
    if (!m2sdr_cli_finalize_device(&dev))
        return -1;
    if (strcmp(m2sdr_cli_device_id(&dev), "pcie:/dev/m2sdr3") != 0)
        return -1;
    if (strcmp(m2sdr_cli_pcie_path(&dev), "/dev/m2sdr3") != 0)
        return -1;

    return 0;
}

static int test_discovery_targets(void)
{
    struct m2sdr_discovery_config cfg;
    struct m2sdr_device_addr targets[4];
    size_t count = 0;

    m2sdr_discovery_config_init(&cfg);
    cfg.enable_pcie = false;
    cfg.liteeth_targets = "192.168.1.10; eth:192.168.1.11:2345, 192.168.1.10";
    cfg.liteeth_port = 1234;
    if (m2sdr_get_discovery_targets(&cfg, targets, 4, &count) != M2SDR_ERR_OK)
        return -1;
    if (count != 2)
        return -1;
    if (strcmp(targets[0].identifier, "eth:192.168.1.10:1234") != 0)
        return -1;
    if (strcmp(targets[1].identifier, "eth:192.168.1.11:2345") != 0)
        return -1;

    m2sdr_discovery_config_init(&cfg);
    cfg.enable_liteeth = false;
    cfg.pcie_first = 2;
    cfg.pcie_count = 2;
    if (m2sdr_get_discovery_targets(&cfg, targets, 4, &count) != M2SDR_ERR_OK)
        return -1;
    if (count != 2)
        return -1;
    if (strcmp(targets[0].identifier, "pcie:/dev/m2sdr2") != 0)
        return -1;
    if (strcmp(targets[1].identifier, "pcie:/dev/m2sdr3") != 0)
        return -1;

    if (m2sdr_get_discovery_targets(&cfg, targets, 1, &count) != M2SDR_ERR_RANGE)
        return -1;

    return 0;
}

static int test_cli_numeric_parser(void)
{
    int64_t value = 0;
    uint64_t uvalue = 0;
    uint32_t u32value = 0;
    unsigned unsigned_value = 0;
    int int_value = 0;
    double dvalue = 0.0;
    uint16_t u16value = 0;
    uint8_t u8value = 0;
    bool bvalue = false;

    if (m2sdr_cli_parse_int64("30720000", &value) != 0 || value != 30720000)
        return -1;
    if (m2sdr_cli_parse_int64("30.72e6", &value) != 0 || value != 30720000)
        return -1;
    if (m2sdr_cli_parse_int64("20M", &value) != 0 || value != 20000000)
        return -1;
    if (m2sdr_cli_parse_int64("2.4e9", &value) != 0 || value != 2400000000LL)
        return -1;
    if (m2sdr_cli_parse_int64(" 1.25M ", &value) != 0 || value != 1250000)
        return -1;
    if (m2sdr_cli_parse_int64("-2k", &value) != 0 || value != -2000)
        return -1;
    if (m2sdr_cli_parse_int64("10.5", &value) == 0)
        return -1;
    if (m2sdr_cli_parse_int64("10.01", &value) == 0)
        return -1;
    if (m2sdr_cli_parse_int64("30.72foo", &value) == 0)
        return -1;
    if (m2sdr_cli_parse_int64("nan", &value) == 0)
        return -1;
    if (m2sdr_cli_parse_int64(NULL, &value) == 0)
        return -1;
    if (m2sdr_cli_parse_int64("1", NULL) == 0)
        return -1;

    if (m2sdr_cli_parse_double("30.72e6", &dvalue) != 0 || dvalue != 30720000.0)
        return -1;
    if (m2sdr_cli_parse_double("2.4G", &dvalue) != 0 || dvalue != 2400000000.0)
        return -1;
    if (m2sdr_cli_parse_double(" 1.5k ", &dvalue) != 0 || dvalue != 1500.0)
        return -1;
    if (m2sdr_cli_parse_double("-1.25", &dvalue) != 0 || dvalue != -1.25)
        return -1;
    if (m2sdr_cli_parse_double("1.0foo", &dvalue) == 0)
        return -1;
    if (m2sdr_cli_parse_double("inf", &dvalue) == 0)
        return -1;
    if (m2sdr_cli_parse_double(NULL, &dvalue) == 0)
        return -1;
    if (m2sdr_cli_parse_double("1", NULL) == 0)
        return -1;

    if (m2sdr_cli_parse_u64("0x100", &uvalue) != 0 || uvalue != 0x100)
        return -1;
    if (m2sdr_cli_parse_u64(" 42 ", &uvalue) != 0 || uvalue != 42)
        return -1;
    if (m2sdr_cli_parse_u64("-1", &uvalue) == 0)
        return -1;
    if (m2sdr_cli_parse_u64("12bad", &uvalue) == 0)
        return -1;
    if (m2sdr_cli_parse_u64("1k", &uvalue) == 0)
        return -1;
    if (m2sdr_cli_parse_u64(NULL, &uvalue) == 0)
        return -1;
    if (m2sdr_cli_parse_u64("1", NULL) == 0)
        return -1;

    if (m2sdr_cli_parse_u32("4294967295", &u32value) != 0 || u32value != UINT32_MAX)
        return -1;
    if (m2sdr_cli_parse_u32("4294967296", &u32value) == 0)
        return -1;
    if (m2sdr_cli_parse_u32("-1", &u32value) == 0)
        return -1;
    if (m2sdr_cli_parse_u32("1", NULL) == 0)
        return -1;

    if (m2sdr_cli_parse_u16("65535", &u16value) != 0 || u16value != UINT16_MAX)
        return -1;
    if (m2sdr_cli_parse_u16("65536", &u16value) == 0)
        return -1;
    if (m2sdr_cli_parse_u16("-1", &u16value) == 0)
        return -1;
    if (m2sdr_cli_parse_u16("1", NULL) == 0)
        return -1;

    if (m2sdr_cli_parse_u8("255", &u8value) != 0 || u8value != UINT8_MAX)
        return -1;
    if (m2sdr_cli_parse_u8("256", &u8value) == 0)
        return -1;
    if (m2sdr_cli_parse_u8("-1", &u8value) == 0)
        return -1;
    if (m2sdr_cli_parse_u8("1", NULL) == 0)
        return -1;

    if (m2sdr_cli_parse_bool("enabled", &bvalue) != 0 || !bvalue)
        return -1;
    if (m2sdr_cli_parse_bool("OFF", &bvalue) != 0 || bvalue)
        return -1;
    if (m2sdr_cli_parse_bool("maybe", &bvalue) == 0)
        return -1;
    if (m2sdr_cli_parse_bool(NULL, &bvalue) == 0)
        return -1;
    if (m2sdr_cli_parse_bool("true", NULL) == 0)
        return -1;

    if (m2sdr_cli_parse_uint_range("3", 0, 3, &unsigned_value) != 0 || unsigned_value != 3)
        return -1;
    if (m2sdr_cli_parse_uint_range("4", 0, 3, &unsigned_value) == 0)
        return -1;
    if (m2sdr_cli_parse_uint_range("1", 3, 0, &unsigned_value) == 0)
        return -1;
    if (m2sdr_cli_parse_uint_range("1", 0, 3, NULL) == 0)
        return -1;
    if (m2sdr_cli_parse_int_range("-1", -2, 2, &int_value) != 0 || int_value != -1)
        return -1;
    if (m2sdr_cli_parse_int_range("3", -2, 2, &int_value) == 0)
        return -1;
    if (m2sdr_cli_parse_int_range("1", 2, -2, &int_value) == 0)
        return -1;
    if (m2sdr_cli_parse_int_range("1", -2, 2, NULL) == 0)
        return -1;
    if (m2sdr_cli_parse_double_range("0.5", 0.0, 1.0, &dvalue) != 0 || dvalue != 0.5)
        return -1;
    if (m2sdr_cli_parse_double_range("1.5", 0.0, 1.0, &dvalue) == 0)
        return -1;
    if (m2sdr_cli_parse_double_range("-1.5", -2.0, 0.0, &dvalue) != 0 || dvalue != -1.5)
        return -1;
    if (m2sdr_cli_parse_double_range("0.5", 1.0, 0.0, &dvalue) == 0)
        return -1;
    if (m2sdr_cli_parse_double_range("0.5", 0.0, 1.0, NULL) == 0)
        return -1;

    return 0;
}

static int test_cli_format_parser(void)
{
    enum m2sdr_format format = M2SDR_FORMAT_SC16_Q11;

    if (m2sdr_cli_parse_format("sc16", &format) != 0 || format != M2SDR_FORMAT_SC16_Q11)
        return -1;
    if (m2sdr_cli_parse_format("sc8", &format) != 0 || format != M2SDR_FORMAT_SC8_Q7)
        return -1;
    if (m2sdr_cli_parse_format("bfp8", &format) != 0 || format != M2SDR_FORMAT_BFP8_Q11)
        return -1;
    if (m2sdr_cli_parse_format("ci16", &format) == 0)
        return -1;
    if (m2sdr_cli_parse_format(NULL, &format) == 0)
        return -1;
    if (m2sdr_cli_parse_format("sc16", NULL) == 0)
        return -1;
    if (strcmp(m2sdr_cli_format_name(M2SDR_FORMAT_SC16_Q11), "sc16") != 0)
        return -1;
    if (strcmp(m2sdr_cli_format_name(M2SDR_FORMAT_SC8_Q7), "sc8") != 0)
        return -1;
    if (strcmp(m2sdr_cli_format_name(M2SDR_FORMAT_BFP8_Q11), "bfp8") != 0)
        return -1;

    return 0;
}

static int test_rx_gain_mode_helpers(void)
{
    enum m2sdr_rx_gain_mode mode = M2SDR_RX_GAIN_MODE_MANUAL;

    if (m2sdr_parse_rx_gain_mode("manual", &mode) != M2SDR_ERR_OK ||
        mode != M2SDR_RX_GAIN_MODE_MANUAL)
        return -1;
    if (m2sdr_parse_rx_gain_mode("slow", &mode) != M2SDR_ERR_OK ||
        mode != M2SDR_RX_GAIN_MODE_SLOW_ATTACK_AGC)
        return -1;
    if (m2sdr_parse_rx_gain_mode("fast-attack", &mode) != M2SDR_ERR_OK ||
        mode != M2SDR_RX_GAIN_MODE_FAST_ATTACK_AGC)
        return -1;
    if (m2sdr_parse_rx_gain_mode("hybrid", &mode) != M2SDR_ERR_OK ||
        mode != M2SDR_RX_GAIN_MODE_HYBRID_AGC)
        return -1;
    if (m2sdr_parse_rx_gain_mode("bad", &mode) != M2SDR_ERR_PARSE)
        return -1;
    if (m2sdr_parse_rx_gain_mode(NULL, &mode) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_parse_rx_gain_mode("slow", NULL) != M2SDR_ERR_INVAL)
        return -1;

    if (strcmp(m2sdr_rx_gain_mode_name(M2SDR_RX_GAIN_MODE_MANUAL), "manual") != 0)
        return -1;
    if (strcmp(m2sdr_rx_gain_mode_name(M2SDR_RX_GAIN_MODE_SLOW_ATTACK_AGC), "slow") != 0)
        return -1;
    if (strcmp(m2sdr_rx_gain_mode_name(M2SDR_RX_GAIN_MODE_FAST_ATTACK_AGC), "fast") != 0)
        return -1;
    if (strcmp(m2sdr_rx_gain_mode_name(M2SDR_RX_GAIN_MODE_HYBRID_AGC), "hybrid") != 0)
        return -1;

    return 0;
}

static int test_format_size_helpers(void)
{
    if (m2sdr_format_size(M2SDR_FORMAT_SC16_Q11) != 4)
        return -1;
    if (m2sdr_format_size(M2SDR_FORMAT_SC8_Q7) != 2)
        return -1;
    if (m2sdr_format_size(M2SDR_FORMAT_BFP8_Q11) != M2SDR_BFP8_BLOCK_BYTES)
        return -1;
    if (m2sdr_bytes_to_samples(M2SDR_FORMAT_BFP8_Q11, M2SDR_BUFFER_BYTES) !=
        M2SDR_BUFFER_BYTES / M2SDR_BFP8_BLOCK_BYTES)
        return -1;
    if (m2sdr_samples_to_bytes(M2SDR_FORMAT_BFP8_Q11, 2) != 2 * M2SDR_BFP8_BLOCK_BYTES)
        return -1;

    return 0;
}

static int test_dma_header_helper(void)
{
    uint8_t header[16];
    uint64_t timestamp = 0;

    memset(header, 0, sizeof(header));
    m2sdr_tool_write_dma_header(header, 123456789ULL);

    if (m2sdr_tool_parse_dma_header(header, &timestamp) != 1)
        return -1;
    if (timestamp != 123456789ULL)
        return -1;

    header[0] ^= 0xff;
    timestamp = 0;
    if (m2sdr_tool_parse_dma_header(header, &timestamp) != 0)
        return -1;

    return 0;
}

static int test_rx_gain_tag_parse(void)
{
    uint8_t header[16];
    struct m2sdr_rx_gain_tag tag;
    uint64_t word, ts = 0x0123456789abcdefULL, parsed_ts = 0;

    /* Legacy sync word: no tag, still a valid header. */
    word = 0x5aa55aa55aa55aa5ULL;
    memcpy(header, &word, 8);
    memcpy(header + 8, &ts, 8);
    if (m2sdr_parse_rx_gain_tag(header, &tag) != 0)
        return -1;
    if (m2sdr_tool_parse_dma_header(header, &parsed_ts) != 1 || parsed_ts != ts)
        return -1;

    /* v1 tag: VALID+CHANGED, BASE 40, ends 40/41/43/42 (gateware/header.py rx_gain_tag_word). */
    word = 0x5aa5ULL | (1ULL << 16) | (1ULL << 20) | (1ULL << 22) | (40ULL << 24) |
           (40ULL << 32) | (41ULL << 40) | (43ULL << 48) | (42ULL << 56);
    memcpy(header, &word, 8);
    if (m2sdr_parse_rx_gain_tag(header, &tag) != 1)
        return -1;
    if (tag.timestamp != ts || tag.version != M2SDR_RX_GAIN_TAG_VERSION_1)
        return -1;
    if (tag.flags != (M2SDR_RX_GAIN_TAG_FLAG_VALID | M2SDR_RX_GAIN_TAG_FLAG_CHANGED))
        return -1;
    if (tag.gain_index != 40 || tag.gain_index_min != 40 || tag.gain_index_max != 43)
        return -1;
    if (tag.chunk_gain_index[0] != 40 || tag.chunk_gain_index[1] != 41 ||
        tag.chunk_gain_index[2] != 43 || tag.chunk_gain_index[3] != 42)
        return -1;
    parsed_ts = 0;
    if (m2sdr_tool_parse_dma_header(header, &parsed_ts) != 1 || parsed_ts != ts)
        return -1;

    /* Anything else is not a header. */
    word ^= 0xffULL;
    memcpy(header, &word, 8);
    if (m2sdr_parse_rx_gain_tag(header, &tag) != M2SDR_ERR_PARSE)
        return -1;
    return 0;
}

static int test_rx_gain_tag_chunk(void)
{
    /* SC16 1T1R, 1022 payload words = 2044 samples: chunk ends on words 255, 510, 766, 1021, i.e.
     * on the words holding samples 511, 1021, 1532, 2043 (511 samples per chunk, as bladeRF). */
    if (m2sdr_rx_gain_tag_chunk(M2SDR_FORMAT_SC16_Q11, 2044, 0) != 0)
        return -1;
    if (m2sdr_rx_gain_tag_chunk(M2SDR_FORMAT_SC16_Q11, 2044, 511) != 0)
        return -1;
    if (m2sdr_rx_gain_tag_chunk(M2SDR_FORMAT_SC16_Q11, 2044, 512) != 1)
        return -1;
    if (m2sdr_rx_gain_tag_chunk(M2SDR_FORMAT_SC16_Q11, 2044, 1021) != 1)
        return -1;
    if (m2sdr_rx_gain_tag_chunk(M2SDR_FORMAT_SC16_Q11, 2044, 1533) != 2)
        return -1;
    if (m2sdr_rx_gain_tag_chunk(M2SDR_FORMAT_SC16_Q11, 2044, 1534) != 3)
        return -1;
    if (m2sdr_rx_gain_tag_chunk(M2SDR_FORMAT_SC16_Q11, 2044, 2043) != 3)
        return -1;
    /* SC8: 4 samples per word, same word boundaries. */
    if (m2sdr_rx_gain_tag_chunk(M2SDR_FORMAT_SC8_Q7, 4088, 1023) != 0)
        return -1;
    if (m2sdr_rx_gain_tag_chunk(M2SDR_FORMAT_SC8_Q7, 4088, 1024) != 1)
        return -1;
    return 0;
}

/* Write a small RX gain table as CSV and as .tbl (libbladeRF image layout); both must load the
 * same corrections. Rows: RX1 (chain 0) at 3 LOs, RX2 (chain 2) at 2 LOs, one RX1 row at another
 * gain that must be ignored. gain_corr = dBFS - dBm_in - G. */
static const struct {
    uint8_t chain; int32_t gain; float vsg; uint64_t sig, lo; int32_t rssi; float dbfs;
} gc_rows[] = {
    {0, 0, -20.0f, 100200000ull, 100000000ull, -40, -30.0f}, /* corr -10 */
    {0, 0, -20.0f, 300200000ull, 300000000ull, -40, -26.0f}, /* corr  -6 */
    {0, 0, -20.0f, 200200000ull, 200000000ull, -40, -28.0f}, /* corr  -8 (out of order) */
    {2, 0, -20.0f, 100200000ull, 100000000ull, -40, -21.0f}, /* corr  -1 */
    {2, 0, -20.0f, 200200000ull, 200000000ull, -40, -23.0f}, /* corr  -3 */
    {0, 10, -20.0f, 100200000ull, 100000000ull, -40, 0.0f},  /* other gain: ignored */
};

static int gc_write_csv(const char *path)
{
    FILE *f = fopen(path, "w");
    if (!f)
        return -1;
    fprintf(f, "Serial: 0123456789abcdef0123456789abcdef\n");
    fprintf(f, "RX Chain,RX Gain,VSG Power into bladeRF RX (dBm),Frequency of signal (Hz),"
               "Frequency of bladeRF+PXI (Hz),AD9361 RSSI register value,"
               "Power of Signal from Full Scale (dBFS)\n");
    for (size_t i = 0; i < sizeof(gc_rows) / sizeof(gc_rows[0]); i++)
        fprintf(f, "%u,%d,%f,%llu,%llu,%d,%f\n", gc_rows[i].chain, gc_rows[i].gain,
                gc_rows[i].vsg, (unsigned long long)gc_rows[i].sig,
                (unsigned long long)gc_rows[i].lo, gc_rows[i].rssi, gc_rows[i].dbfs);
    fclose(f);
    return 0;
}

static int gc_write_tbl(const char *path)
{
    uint8_t hdr[226];
    size_t n = sizeof(gc_rows) / sizeof(gc_rows[0]);
    uint32_t len = 33 + (uint32_t)n * 33;
    FILE *f = fopen(path, "wb");
    if (!f)
        return -1;
    memset(hdr, 0, sizeof(hdr));
    memcpy(hdr, "bladeRF", 7);
    hdr[222] = (uint8_t)(len >> 24); hdr[223] = (uint8_t)(len >> 16);
    hdr[224] = (uint8_t)(len >> 8);  hdr[225] = (uint8_t)len;
    fwrite(hdr, 1, sizeof(hdr), f);
    char serial[33] = "0123456789abcdef0123456789abcdef";
    fwrite(serial, 1, 33, f);
    for (size_t i = 0; i < n; i++) {
        fwrite(&gc_rows[i].chain, 1, 1, f);
        fwrite(&gc_rows[i].gain, 4, 1, f);
        fwrite(&gc_rows[i].vsg, 4, 1, f);
        fwrite(&gc_rows[i].sig, 8, 1, f);
        fwrite(&gc_rows[i].lo, 8, 1, f);
        fwrite(&gc_rows[i].rssi, 4, 1, f);
        fwrite(&gc_rows[i].dbfs, 4, 1, f);
    }
    fclose(f);
    return 0;
}

static int gc_near(double a, double b) { return a - b < 1e-4 && b - a < 1e-4; }

static int gc_check(const char *path)
{
    struct m2sdr_gain_cal *rx1 = NULL, *rx2 = NULL;
    struct m2sdr_gain_cal_info info;
    double c;
    int ok = 0;

    if (m2sdr_gain_cal_load(path, 0, &rx1) != M2SDR_ERR_OK ||
        m2sdr_gain_cal_load(path, 1, &rx2) != M2SDR_ERR_OK)
        goto out;
    if (m2sdr_gain_cal_get_info(rx1, &info) != M2SDR_ERR_OK || info.n_entries != 3 ||
        info.start_freq_hz != 100000000ull || info.stop_freq_hz != 300000000ull ||
        info.gain_db != 0 || strcmp(info.serial, "0123456789abcdef0123456789abcdef") != 0)
        goto out;
    /* Exact rows, interpolation, clamping at both ends. */
    if (m2sdr_gain_cal_correction(rx1, 200000000ull, &c) || !gc_near(c, -8.0)) goto out;
    if (m2sdr_gain_cal_correction(rx1, 150000000ull, &c) || !gc_near(c, -9.0)) goto out;
    if (m2sdr_gain_cal_correction(rx1, 275000000ull, &c) || !gc_near(c, -6.5)) goto out;
    if (m2sdr_gain_cal_correction(rx1, 50000000ull,  &c) || !gc_near(c, -10.0)) goto out;
    if (m2sdr_gain_cal_correction(rx1, 6000000000ull, &c) || !gc_near(c, -6.0)) goto out;
    /* RX2 from the chain-2 rows. */
    if (m2sdr_gain_cal_correction(rx2, 150000000ull, &c) || !gc_near(c, -2.0)) goto out;
    ok = 1;
out:
    m2sdr_gain_cal_free(rx1);
    m2sdr_gain_cal_free(rx2);
    return ok ? 0 : -1;
}

static int test_rx_gain_calibration_tables(void)
{
    char dir[] = "/tmp/m2sdr_gain_cal_XXXXXX";
    char csv[64], tbl[64], bad[64];
    struct m2sdr_gain_cal *cal = NULL;
    int rc = -1;

    if (!mkdtemp(dir))
        return -1;
    snprintf(csv, sizeof(csv), "%s/t.csv", dir);
    snprintf(tbl, sizeof(tbl), "%s/t.tbl", dir);
    snprintf(bad, sizeof(bad), "%s/bad.csv", dir);
    if (gc_write_csv(csv) || gc_write_tbl(tbl))
        goto out;
    if (gc_check(csv) || gc_check(tbl))
        goto out;
    /* Not a gain table; and a missing file. */
    FILE *f = fopen(bad, "w");
    if (!f)
        goto out;
    fprintf(f, "Serial: x\nnot,a,gain,table\n");
    fclose(f);
    if (m2sdr_gain_cal_load(bad, 0, &cal) != M2SDR_ERR_PARSE || cal)
        goto out;
    if (m2sdr_gain_cal_load("/nonexistent/x.csv", 0, &cal) != M2SDR_ERR_IO)
        goto out;
    if (m2sdr_gain_cal_load(csv, 2, &cal) != M2SDR_ERR_INVAL)
        goto out;
    rc = 0;
out:
    unlink(csv);
    unlink(tbl);
    unlink(bad);
    rmdir(dir);
    return rc;
}

static int test_stream_direction_validation(void)
{
    struct m2sdr_dev dev;
    struct m2sdr_sync_params params;
    int16_t samples[8];

    memset(&dev, 0, sizeof(dev));
    m2sdr_sync_params_init(&params);
    params.direction = (enum m2sdr_direction)42;
    params.buffer_size = m2sdr_bytes_to_samples(M2SDR_FORMAT_SC16_Q11, M2SDR_BUFFER_BYTES);

    if (m2sdr_sync_config_ex(&dev, &params) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_get_buffer(&dev, (enum m2sdr_direction)42, (void **)&params, &params.buffer_size, 1) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_try_get_buffer(&dev, (enum m2sdr_direction)42, (void **)&params, &params.buffer_size) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_sync_rx(&dev, samples, 8, NULL, 1) != M2SDR_ERR_STATE)
        return -1;
    if (m2sdr_sync_tx(&dev, samples, 8, NULL, 1) != M2SDR_ERR_STATE)
        return -1;

    return 0;
}

static int test_stream_config_size_validation(void)
{
    struct m2sdr_dev dev;
    unsigned sc16_samples = m2sdr_bytes_to_samples(M2SDR_FORMAT_SC16_Q11, M2SDR_BUFFER_BYTES);
    int log_enabled = m2sdr_log_is_enabled();
    int ret = -1;

    memset(&dev, 0, sizeof(dev));
    dev.fd = -1;
    m2sdr_set_log_enabled(false);

    if (m2sdr_sync_config(NULL, M2SDR_RX, M2SDR_FORMAT_SC16_Q11,
                          0, sc16_samples, 0, 1000) != M2SDR_ERR_INVAL)
        goto out;
    if (m2sdr_sync_config(&dev, M2SDR_RX, M2SDR_FORMAT_SC16_Q11,
                          0, 0, 0, 1000) != M2SDR_ERR_INVAL)
        goto out;
    /* On LitePCIe the exact sample-count check runs against the ring geometry
     * the kernel reports, i.e. after the device opens; exercise the mismatch
     * path through the LiteEth transport, whose payload size is static. */
    dev.transport = M2SDR_TRANSPORT_LITEETH;
    if (m2sdr_sync_config(&dev, M2SDR_RX, M2SDR_FORMAT_SC16_Q11,
                          0, sc16_samples - 1, 0, 1000) != M2SDR_ERR_RANGE)
        goto out;
    dev.transport = M2SDR_TRANSPORT_LITEPCIE;
    if (m2sdr_sync_config(&dev, M2SDR_RX, (enum m2sdr_format)99,
                          0, sc16_samples, 0, 1000) != M2SDR_ERR_UNSUPPORTED)
        goto out;

    ret = 0;
out:
    m2sdr_set_log_enabled(log_enabled != 0);
    return ret;
}

static int test_stream_stats_validation(void)
{
    struct m2sdr_dev dev;
    struct m2sdr_stream_stats stats;

    memset(&dev, 0, sizeof(dev));
    dev.fd = -1;
    dev.transport = M2SDR_TRANSPORT_LITEPCIE;

    if (m2sdr_get_stream_stats(NULL, M2SDR_RX, &stats) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_get_stream_stats(&dev, (enum m2sdr_direction)42, &stats) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_get_stream_stats(&dev, M2SDR_RX, NULL) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_get_stream_stats(&dev, M2SDR_RX, &stats) != M2SDR_ERR_STATE)
        return -1;
    if (m2sdr_clear_stream_stats(NULL, M2SDR_RX) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_clear_stream_stats(&dev, (enum m2sdr_direction)42) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_clear_stream_stats(&dev, M2SDR_TX) != M2SDR_ERR_STATE)
        return -1;

    dev.transport = M2SDR_TRANSPORT_LITEETH;
    if (m2sdr_get_stream_stats(&dev, M2SDR_RX, &stats) != M2SDR_ERR_STATE)
        return -1;
    if (m2sdr_clear_stream_stats(&dev, M2SDR_RX) != M2SDR_ERR_UNSUPPORTED)
        return -1;

    return 0;
}

static int test_rf_range_validation(void)
{
    struct m2sdr_dev dev;
    struct m2sdr_config cfg;
    enum m2sdr_rx_gain_mode gain_mode = M2SDR_RX_GAIN_MODE_MANUAL;

    memset(&dev, 0, sizeof(dev));
    m2sdr_config_init(&cfg);

    cfg.sample_rate = -1;
    if (m2sdr_apply_config(&dev, &cfg) != M2SDR_ERR_RANGE)
        return -1;

    m2sdr_config_init(&cfg);
    cfg.tx_att = 100;
    if (m2sdr_apply_config(&dev, &cfg) != M2SDR_ERR_RANGE)
        return -1;

    m2sdr_config_init(&cfg);
    cfg.clock_source = (enum m2sdr_clock_source)99;
    if (m2sdr_apply_config(&dev, &cfg) != M2SDR_ERR_INVAL)
        return -1;

    if (m2sdr_set_sample_rate(&dev, -1) != M2SDR_ERR_RANGE)
        return -1;
    if (m2sdr_set_bandwidth(&dev, -1) != M2SDR_ERR_RANGE)
        return -1;

    if (m2sdr_set_channel_mode(NULL, 2, 0, 0) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_set_channel_mode(&dev, 3, 0, 0) != M2SDR_ERR_RANGE)
        return -1;
    if (m2sdr_set_channel_mode(&dev, 2, 2, 0) != M2SDR_ERR_RANGE)
        return -1;
    if (m2sdr_set_channel_mode(&dev, 2, 0, 0) != M2SDR_ERR_STATE)
        return -1;

    if (m2sdr_set_rx_gain_mode(NULL, 0, M2SDR_RX_GAIN_MODE_MANUAL) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_set_rx_gain_mode_all(NULL, M2SDR_RX_GAIN_MODE_MANUAL) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_set_rx_gain_mode(&dev, 2, M2SDR_RX_GAIN_MODE_MANUAL) != M2SDR_ERR_RANGE)
        return -1;
    if (m2sdr_set_rx_gain_mode(&dev, 0, (enum m2sdr_rx_gain_mode)99) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_set_rx_gain_mode(&dev, 0, M2SDR_RX_GAIN_MODE_MANUAL) != M2SDR_ERR_STATE)
        return -1;

    if (m2sdr_get_rx_gain_mode(NULL, 0, &gain_mode) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_get_rx_gain_mode(&dev, 0, NULL) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_get_rx_gain_mode(&dev, 2, &gain_mode) != M2SDR_ERR_RANGE)
        return -1;
    if (m2sdr_get_rx_gain_mode(&dev, 0, &gain_mode) != M2SDR_ERR_STATE)
        return -1;

    m2sdr_config_init(&cfg);
    if (!cfg.program_rx_gains || cfg.program_rx_gain_modes ||
        cfg.rx_gain_mode1 != M2SDR_RX_GAIN_MODE_MANUAL ||
        cfg.rx_gain_mode2 != M2SDR_RX_GAIN_MODE_MANUAL)
        return -1;
    cfg.program_rx_gain_modes = true;
    cfg.rx_gain_mode1 = (enum m2sdr_rx_gain_mode)99;
    if (m2sdr_apply_config(&dev, &cfg) != M2SDR_ERR_INVAL)
        return -1;

    if (m2sdr_set_agc_pin(NULL, true) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_get_agc_pin(NULL, NULL) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_configure_agc_counter(NULL, M2SDR_AGC_DETECTOR_RX1_LOW, NULL) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_clear_agc_counter(NULL, M2SDR_AGC_DETECTOR_RX1_LOW) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_get_agc_count(NULL, M2SDR_AGC_DETECTOR_RX1_LOW, NULL) != M2SDR_ERR_INVAL)
        return -1;

    return 0;
}

static int test_apply_config_if_needed_validation(void)
{
    struct m2sdr_dev dev;
    struct m2sdr_config cfg;
    struct m2sdr_config other;

    memset(&dev, 0, sizeof(dev));
    m2sdr_config_init(&cfg);

    if (m2sdr_apply_config_if_needed(NULL, &cfg) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_apply_config_if_needed(&dev, NULL) != M2SDR_ERR_INVAL)
        return -1;

    other = cfg;
    other.sample_rate = -1;
    if (m2sdr_apply_config_if_needed(&dev, &other) != M2SDR_ERR_RANGE)
        return -1;

    dev.ad9361_phy = (struct ad9361_rf_phy *)(uintptr_t)1;
    dev.rf_last_config = cfg;
    dev.rf_last_config_valid = 1;
    if (m2sdr_apply_config_if_needed(&dev, &cfg) != M2SDR_ERR_OK)
        return -1;

    other = cfg;
    other.rx_freq++;
    if (m2sdr_apply_config_if_needed(&dev, &other) != M2SDR_ERR_STATE)
        return -1;

    dev.rf_last_config_valid = 0;
    if (m2sdr_apply_config_if_needed(&dev, &cfg) != M2SDR_ERR_STATE)
        return -1;

    return 0;
}

static int test_transport_helpers(void)
{
    struct m2sdr_dev dev;
    enum m2sdr_transport_kind kind = M2SDR_TRANSPORT_KIND_UNKNOWN;

    memset(&dev, 0, sizeof(dev));
    dev.transport = M2SDR_TRANSPORT_LITEPCIE;
    dev.fd = 42;
    if (m2sdr_get_transport(&dev, &kind) != M2SDR_ERR_OK)
        return -1;
    if (kind != M2SDR_TRANSPORT_KIND_LITEPCIE)
        return -1;
    if (m2sdr_get_fd(&dev) != 42)
        return -1;
    if (m2sdr_get_eb_handle(&dev) != NULL)
        return -1;
    if ((intptr_t)m2sdr_get_handle(&dev) != 42)
        return -1;

    dev.transport = M2SDR_TRANSPORT_LITEETH;
    dev.eb = (struct eb_connection *)(uintptr_t)0x10000;
    if (m2sdr_get_transport(&dev, &kind) != M2SDR_ERR_OK)
        return -1;
    if (kind != M2SDR_TRANSPORT_KIND_LITEETH)
        return -1;
    if (m2sdr_get_fd(&dev) != -1)
        return -1;
    if (m2sdr_get_eb_handle(&dev) != dev.eb)
        return -1;
    if (m2sdr_get_handle(&dev) != dev.eb)
        return -1;

    if (m2sdr_get_transport(NULL, &kind) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_get_transport(&dev, NULL) != M2SDR_ERR_INVAL)
        return -1;

    return 0;
}

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

/* A packet as the --with-rx-vrt gateware lays it out (gateware/vrt.py VRTRXFramer). */
static int test_vrt_parse(void)
{
    static uint8_t buf[8192];
    struct m2sdr_vrt_packet pkt;
    int16_t iq[4];
    unsigned words = 8192 / 4;

    memset(buf, 0, sizeof(buf));
    put_be32(buf + 0, (1u << 28) | (1u << 27) | (1u << 26) | (1u << 22) | (2u << 20) | (5u << 16) | words);
    put_be32(buf + 4, 0x4d325644u);
    put_be32(buf + 8, M2SDR_VRT_OUI_DS);
    put_be32(buf + 12, M2SDR_VRT_CLASS_SC16);
    put_be32(buf + 16, 1800000003u);
    put_be32(buf + 20, 0x74u);          /* TSF = 0x74_6a52_8800 = 500000000000 ps. */
    put_be32(buf + 24, 0x6a528800u);
    put_be32(buf + 28, 0x7fff8000u);    /* I = 32767, Q = -32768. */
    put_be32(buf + 32, 0x0001fffeu);    /* I = 1, Q = -2. */
    /* Trailer: enables 31, 30, 29, 24; Calibrated Time, Valid Data, Sample Loss set; no lock. */
    put_be32(buf + 8192 - 4, (1u << 31) | (1u << 30) | (1u << 29) | (1u << 24) | (1u << 19) | (1u << 18) | (1u << 12));

    if (m2sdr_vrt_parse(buf, sizeof(buf), &pkt) != M2SDR_ERR_OK)
        return 1;
    if (pkt.packet_type != 1 || pkt.packet_count != 5 || pkt.size_words != words ||
        pkt.tsi_type != 1 || pkt.tsf_type != 2 || pkt.stream_id != 0x4d325644u ||
        pkt.class_oui != M2SDR_VRT_OUI_DS || pkt.class_codes != M2SDR_VRT_CLASS_SC16 ||
        pkt.tsi != 1800000003u || pkt.tsf != 500000000000ull ||
        pkt.payload_words != M2SDR_VRT_PAYLOAD_WORDS || pkt.payload != (const uint32_t *)(buf + 28) ||
        !pkt.calibrated || !pkt.valid_data || pkt.ref_lock || !pkt.sample_loss)
        return 1;
    m2sdr_vrt_payload_to_sc16(pkt.payload, 2, iq);
    if (iq[0] != 32767 || iq[1] != -32768 || iq[2] != 1 || iq[3] != -2)
        return 1;
    /* A legacy buffer (sync word first) and a short buffer are refused. */
    memset(buf, 0xa5, 8);
    buf[0] = 0xa5; buf[1] = 0x5a;
    if (m2sdr_vrt_parse(buf, sizeof(buf), &pkt) != M2SDR_ERR_INVAL)
        return 1;
    if (m2sdr_vrt_parse(buf, 16, &pkt) != M2SDR_ERR_INVAL)
        return 1;
    /* Without the RX VRT feature the CSR calls are refused before touching the device. */
    if (m2sdr_set_rx_vrt(NULL, true, 0, 0) != M2SDR_ERR_INVAL ||
        m2sdr_m2_gpio_set(NULL, M2SDR_M2_GPIO_GPIO4, M2SDR_M2_GPIO_HIGH) != M2SDR_ERR_INVAL)
        return 1;
    if (strcmp(m2sdr_m2_gpio_name(M2SDR_M2_GPIO_GPIO5), "gpio5") != 0 || m2sdr_m2_gpio_name(7) != NULL)
        return 1;
    return 0;
}

int main(void)
{
    if (test_vrt_parse() != 0) {
        fprintf(stderr, "test_vrt_parse failed\n");
        return 1;
    }
    if (test_parse_identifier_invalid_ports() != 0) {
        fprintf(stderr, "test_parse_identifier_invalid_ports failed\n");
        return 1;
    }
    if (test_parse_identifier_forms() != 0) {
        fprintf(stderr, "test_parse_identifier_forms failed\n");
        return 1;
    }
    if (test_cli_device_selection() != 0) {
        fprintf(stderr, "test_cli_device_selection failed\n");
        return 1;
    }
    if (test_discovery_targets() != 0) {
        fprintf(stderr, "test_discovery_targets failed\n");
        return 1;
    }
    if (test_cli_numeric_parser() != 0) {
        fprintf(stderr, "test_cli_numeric_parser failed\n");
        return 1;
    }
    if (test_cli_format_parser() != 0) {
        fprintf(stderr, "test_cli_format_parser failed\n");
        return 1;
    }
    if (test_rx_gain_mode_helpers() != 0) {
        fprintf(stderr, "test_rx_gain_mode_helpers failed\n");
        return 1;
    }
    if (test_format_size_helpers() != 0) {
        fprintf(stderr, "test_format_size_helpers failed\n");
        return 1;
    }
    if (test_dma_header_helper() != 0) {
        fprintf(stderr, "test_dma_header_helper failed\n");
        return 1;
    }
    if (test_rx_gain_tag_parse() != 0) {
        fprintf(stderr, "test_rx_gain_tag_parse failed\n");
        return 1;
    }
    if (test_rx_gain_tag_chunk() != 0) {
        fprintf(stderr, "test_rx_gain_tag_chunk failed\n");
        return 1;
    }
    if (test_rx_gain_calibration_tables() != 0) {
        fprintf(stderr, "test_rx_gain_calibration_tables failed\n");
        return 1;
    }
    if (test_stream_direction_validation() != 0) {
        fprintf(stderr, "test_stream_direction_validation failed\n");
        return 1;
    }
    if (test_stream_config_size_validation() != 0) {
        fprintf(stderr, "test_stream_config_size_validation failed\n");
        return 1;
    }
    if (test_stream_stats_validation() != 0) {
        fprintf(stderr, "test_stream_stats_validation failed\n");
        return 1;
    }
    if (test_rf_range_validation() != 0) {
        fprintf(stderr, "test_rf_range_validation failed\n");
        return 1;
    }
    if (test_apply_config_if_needed_validation() != 0) {
        fprintf(stderr, "test_apply_config_if_needed_validation failed\n");
        return 1;
    }
    if (test_transport_helpers() != 0) {
        fprintf(stderr, "test_transport_helpers failed\n");
        return 1;
    }

    printf("test_libm2sdr: ok\n");
    return 0;
}
