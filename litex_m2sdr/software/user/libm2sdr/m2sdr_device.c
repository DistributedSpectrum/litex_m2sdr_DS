/* SPDX-License-Identifier: BSD-2-Clause
 *
 * LiteX-M2SDR library
 *
 * This file is part of LiteX-M2SDR.
 *
 * Copyright (c) 2024-2026 Enjoy-Digital <enjoy-digital.fr>
 *
 */

/* Includes */
/*----------*/

#include <fcntl.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>

#include "csr.h"
#include "m2sdr_internal.h"

/* Defines */
/*---------*/

#define M2SDR_LITEETH_CONTROL_TIMEOUT_MS 500
#define M2SDR_LITEETH_OPEN_PROBE_ATTEMPTS 3
#define M2SDR_LITEETH_OPEN_PROBE_DELAY_US 1000
#define M2SDR_DISCOVERY_DEFAULT_PCIE_FIRST 0
#define M2SDR_DISCOVERY_DEFAULT_PCIE_COUNT 8
#define M2SDR_DISCOVERY_DEFAULT_ETH_TARGETS "192.168.1.50"
#define M2SDR_DISCOVERY_DEFAULT_ETH_PORT 1234

/* Helpers */
/*---------*/

/* Convert an error code to the short public string form used by
 * m2sdr_strerror(). */
static const char *m2sdr_err_str(int err)
{
    switch (err) {
    case M2SDR_ERR_OK:          return "ok";
    case M2SDR_ERR_UNEXPECTED:  return "unexpected";
    case M2SDR_ERR_INVAL:       return "invalid";
    case M2SDR_ERR_IO:          return "io";
    case M2SDR_ERR_TIMEOUT:     return "timeout";
    case M2SDR_ERR_NO_MEM:      return "no_mem";
    case M2SDR_ERR_UNSUPPORTED: return "unsupported";
    case M2SDR_ERR_PARSE:       return "parse";
    case M2SDR_ERR_RANGE:       return "range";
    case M2SDR_ERR_STATE:       return "state";
    case M2SDR_ERR_OVERFLOW:    return "overflow";
    case M2SDR_ERR_UNDERFLOW:   return "underflow";
    default:                    return "unknown";
    }
}

/* Remove trailing newlines from firmware-provided text strings. */
static void m2sdr_trim_nl(char *s)
{
    size_t n;

    if (!s)
        return;

    n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r')) {
        s[n - 1] = '\0';
        n--;
    }
}

static bool m2sdr_identifier_char_is_valid(uint32_t value)
{
    unsigned char c = value & 0xffu;

    if (value == 0xffffffffu)
        return false;
    return c == '\0' || c == '\t' || c == '\n' || c == '\r' ||
        (c >= 0x20 && c <= 0x7e);
}

/* Return the backend-specific default identifier used when the caller does
 * not specify a target. */
static void m2sdr_default_device(char *out, size_t out_len)
{
#ifdef M2SDR_DEFAULT_TRANSPORT_LITEETH
    snprintf(out, out_len, "eth:192.168.1.50:1234");
#else
    snprintf(out, out_len, "/dev/m2sdr0");
#endif
}

/* Accept either explicit transport identifiers ("pcie:", "eth:") or the
 * historical shorthand forms (/dev/m2sdrN and ip[:port]). */
static int m2sdr_parse_identifier(const char *id,
                                  char *path_out, size_t path_len,
                                  char *ip_out, size_t ip_len,
                                  uint16_t *port_out)
{
    char tmp[M2SDR_DEVICE_STR_MAX];
    char *colon;
    char *endptr = NULL;
    unsigned long port_ul = 0;

    if (!id || !id[0]) {
        m2sdr_default_device(tmp, sizeof(tmp));
        id = tmp;
    }

    if (!strncmp(id, "pcie:", 5)) {
        /* Explicit transport prefix: everything after it is treated as a
         * literal device path and bypasses the IP parsing path below. */
        if (strnlen(id + 5, path_len) >= path_len)
            return -1;
        snprintf(path_out, path_len, "%s", id + 5);
        return 0;
    }

    if (!strncmp(id, "eth:", 4))
        id += 4;

    if (id[0] == '/') {
        /* Preserve the historical "/dev/m2sdrN" shorthand accepted by the
         * original utilities. */
        if (strnlen(id, path_len) >= path_len)
            return -1;
        snprintf(path_out, path_len, "%s", id);
        return 0;
    }

    /* Anything else is interpreted as LiteEth shorthand: "ip[:port]". */
    if (strnlen(id, ip_len) >= ip_len)
        return -1;

    snprintf(ip_out, ip_len, "%s", id);
    colon = strchr(ip_out, ':');
    if (colon) {
        if (colon == ip_out || colon[1] == '\0')
            return -1;
        *colon = '\0';
        errno = 0;
        port_ul = strtoul(colon + 1, &endptr, 10);
        if (errno != 0 || endptr == (colon + 1) || *endptr != '\0' || port_ul == 0 || port_ul > 65535)
            return -1;
        *port_out = (uint16_t)port_ul;
    }

    return 0;
}

int m2sdr_test_parse_identifier(const char *id, uint16_t *port_out)
{
    char path[M2SDR_DEVICE_STR_MAX] = {0};
    char ip[M2SDR_DEVICE_STR_MAX] = {0};
    uint16_t port = 1234;
    int rc;

    rc = m2sdr_parse_identifier(id, path, sizeof(path), ip, sizeof(ip), &port);
    if (port_out)
        *port_out = port;
    return rc;
}

int m2sdr_resolve_device_identifier(const char *device_identifier,
                                    struct m2sdr_device_addr *addr)
{
    if (!addr)
        return M2SDR_ERR_INVAL;

    memset(addr, 0, sizeof(*addr));
    addr->port = 1234;

    if (m2sdr_parse_identifier(device_identifier,
                               addr->path, sizeof(addr->path),
                               addr->ip, sizeof(addr->ip),
                               &addr->port) != 0) {
        return M2SDR_ERR_PARSE;
    }

    if (addr->path[0] != '\0') {
        addr->transport = M2SDR_TRANSPORT_KIND_LITEPCIE;
        if (strlen(addr->path) + strlen("pcie:") >= sizeof(addr->identifier))
            return M2SDR_ERR_PARSE;
        snprintf(addr->identifier, sizeof(addr->identifier), "pcie:%s", addr->path);
    } else {
        if (addr->ip[0] == '\0')
            snprintf(addr->ip, sizeof(addr->ip), "192.168.1.50");
        addr->transport = M2SDR_TRANSPORT_KIND_LITEETH;
        if (strlen(addr->ip) + strlen("eth::65535") >= sizeof(addr->identifier))
            return M2SDR_ERR_PARSE;
        snprintf(addr->identifier, sizeof(addr->identifier), "eth:%s:%u",
                 addr->ip, (unsigned)addr->port);
    }

    return M2SDR_ERR_OK;
}

static int m2sdr_liteeth_from_eb_error(int err)
{
    switch (err) {
    case EB_ERR_OK:
        return M2SDR_ERR_OK;
    case EB_ERR_TIMEOUT:
    case EB_ERR_INTERRUPTED:
        return M2SDR_ERR_TIMEOUT;
    default:
        return M2SDR_ERR_IO;
    }
}

static int m2sdr_liteeth_probe_control(struct m2sdr_dev *dev)
{
#ifdef CSR_IDENTIFIER_MEM_BASE
    int rc = M2SDR_ERR_IO;

    if (!dev || !dev->eb)
        return M2SDR_ERR_INVAL;

    for (int attempt = 0; attempt < M2SDR_LITEETH_OPEN_PROBE_ATTEMPTS; attempt++) {
        uint32_t value = 0;
        int err = eb_read32_checked(dev->eb, CSR_IDENTIFIER_MEM_BASE, &value);

        rc = m2sdr_liteeth_from_eb_error(err);
        if (rc == M2SDR_ERR_OK && (value & 0xffu) == 'L')
            return M2SDR_ERR_OK;
        if (rc == M2SDR_ERR_TIMEOUT)
            usleep(M2SDR_LITEETH_OPEN_PROBE_DELAY_US);
    }

    return rc == M2SDR_ERR_OK ? M2SDR_ERR_IO : rc;
#else
    (void)dev;
    return M2SDR_ERR_OK;
#endif
}

/* Read one logical 64-bit CSR value stored as hi/lo 32-bit words. */
static int m2sdr_read_reg_u64(struct m2sdr_dev *dev, uint32_t addr, uint64_t *value)
{
    uint32_t high0 = 0;
    uint32_t high1 = 0;
    uint32_t low   = 0;

    if (!dev || !value)
        return M2SDR_ERR_INVAL;

    for (unsigned int attempt = 0; attempt < 4; attempt++) {
        if (m2sdr_reg_read(dev, addr + 0, &high0) != 0)
            return M2SDR_ERR_IO;
        if (m2sdr_reg_read(dev, addr + 4, &low) != 0)
            return M2SDR_ERR_IO;
        if (m2sdr_reg_read(dev, addr + 0, &high1) != 0)
            return M2SDR_ERR_IO;

        if (high0 == high1) {
            *value = ((uint64_t)high0 << 32) | (uint64_t)low;
            return M2SDR_ERR_OK;
        }
    }

    if (m2sdr_reg_read(dev, addr + 4, &low) != 0)
        return M2SDR_ERR_IO;

    *value = ((uint64_t)high1 << 32) | (uint64_t)low;
    return M2SDR_ERR_OK;
}

#if defined(CSR_PTP_DISCIPLINE_LAST_ERROR_ADDR) && \
    defined(CSR_PTP_DISCIPLINE_LAST_PTP_TIME_ADDR) && \
    defined(CSR_PTP_DISCIPLINE_LAST_LOCAL_TIME_ADDR)
static int m2sdr_read_ptp_last_sample(struct m2sdr_dev *dev,
                                      int64_t *last_error_ns,
                                      uint64_t *last_ptp_time_ns,
                                      uint64_t *last_local_time_ns)
{
    uint64_t last_error = 0;

    if (!dev || !last_error_ns || !last_ptp_time_ns || !last_local_time_ns)
        return M2SDR_ERR_INVAL;

#if defined(CSR_PTP_DISCIPLINE_COARSE_STEPS_ADDR) && \
    defined(CSR_PTP_DISCIPLINE_RATE_UPDATES_ADDR)
    /*
     * Read the multi-register sample between servo counters to avoid reporting
     * mixed values when the hardware updates the sample while software reads it.
     */
    for (unsigned int attempt = 0; attempt < 4; attempt++) {
        uint32_t coarse0 = 0;
        uint32_t coarse1 = 0;
        uint32_t rate0 = 0;
        uint32_t rate1 = 0;

        if (m2sdr_reg_read(dev, CSR_PTP_DISCIPLINE_COARSE_STEPS_ADDR, &coarse0) != 0)
            return M2SDR_ERR_IO;
        if (m2sdr_reg_read(dev, CSR_PTP_DISCIPLINE_RATE_UPDATES_ADDR, &rate0) != 0)
            return M2SDR_ERR_IO;
        if (m2sdr_read_reg_u64(dev, CSR_PTP_DISCIPLINE_LAST_ERROR_ADDR, &last_error) != 0)
            return M2SDR_ERR_IO;
        if (m2sdr_read_reg_u64(dev, CSR_PTP_DISCIPLINE_LAST_PTP_TIME_ADDR, last_ptp_time_ns) != 0)
            return M2SDR_ERR_IO;
        if (m2sdr_read_reg_u64(dev, CSR_PTP_DISCIPLINE_LAST_LOCAL_TIME_ADDR, last_local_time_ns) != 0)
            return M2SDR_ERR_IO;
        if (m2sdr_reg_read(dev, CSR_PTP_DISCIPLINE_COARSE_STEPS_ADDR, &coarse1) != 0)
            return M2SDR_ERR_IO;
        if (m2sdr_reg_read(dev, CSR_PTP_DISCIPLINE_RATE_UPDATES_ADDR, &rate1) != 0)
            return M2SDR_ERR_IO;

        *last_error_ns = (int64_t)last_error;
        if (coarse0 == coarse1 && rate0 == rate1)
            return M2SDR_ERR_OK;
    }

    return M2SDR_ERR_OK;
#else
    if (m2sdr_read_reg_u64(dev, CSR_PTP_DISCIPLINE_LAST_ERROR_ADDR, &last_error) != 0)
        return M2SDR_ERR_IO;
    if (m2sdr_read_reg_u64(dev, CSR_PTP_DISCIPLINE_LAST_PTP_TIME_ADDR, last_ptp_time_ns) != 0)
        return M2SDR_ERR_IO;
    if (m2sdr_read_reg_u64(dev, CSR_PTP_DISCIPLINE_LAST_LOCAL_TIME_ADDR, last_local_time_ns) != 0)
        return M2SDR_ERR_IO;
    *last_error_ns = (int64_t)last_error;
    return M2SDR_ERR_OK;
#endif
}
#endif

static int m2sdr_has_eth_ptp(struct m2sdr_dev *dev, bool *present)
{
    struct m2sdr_capabilities caps;

    if (!dev || !present)
        return M2SDR_ERR_INVAL;

    *present = false;
    if (m2sdr_get_capabilities(dev, &caps) != 0)
        return M2SDR_ERR_IO;

    *present = (caps.features & M2SDR_FEATURE_ETH_PTP_MASK) != 0;
    return M2SDR_ERR_OK;
}

static __attribute__((unused)) int m2sdr_has_ptp_clock10(struct m2sdr_dev *dev, bool *present)
{
    if (!dev || !present)
        return M2SDR_ERR_INVAL;

    *present = false;
#if defined(CSR_PTP_CLK10_DISCIPLINE_STATUS_ADDR)
    struct m2sdr_capabilities caps;

    if (m2sdr_get_capabilities(dev, &caps) != 0)
        return M2SDR_ERR_IO;

    *present = (caps.features & M2SDR_FEATURE_ETH_PTP_RFIC_CLOCK_MASK) != 0;
#endif
    return M2SDR_ERR_OK;
}

static int m2sdr_time_owned_by_ptp(struct m2sdr_dev *dev, bool *owned)
{
    bool has_eth_ptp = false;
    int ret = 0;

    if (!owned)
        return M2SDR_ERR_INVAL;

    if (!dev)
        return M2SDR_ERR_INVAL;

    ret = m2sdr_has_eth_ptp(dev, &has_eth_ptp);
    if (ret != M2SDR_ERR_OK)
        return ret;
    if (!has_eth_ptp) {
        *owned = false;
        return M2SDR_ERR_OK;
    }

    /*
     * Host-side time writes should defer whenever the PTP discipline actively
     * owns the TimeGenerator.
     */
#if defined(CSR_PTP_DISCIPLINE_STATUS_ADDR) && \
    defined(CSR_PTP_DISCIPLINE_STATUS_ACTIVE_OFFSET) && \
    defined(CSR_PTP_DISCIPLINE_STATUS_ACTIVE_SIZE)
    {
        uint32_t status = 0;

        if (m2sdr_reg_read(dev, CSR_PTP_DISCIPLINE_STATUS_ADDR, &status) != 0)
            return M2SDR_ERR_IO;

        *owned = ((status >> CSR_PTP_DISCIPLINE_STATUS_ACTIVE_OFFSET) &
            ((1u << CSR_PTP_DISCIPLINE_STATUS_ACTIVE_SIZE) - 1u)) != 0;
        return M2SDR_ERR_OK;
    }
#else
    *owned = false;
    return M2SDR_ERR_OK;
#endif
}

static __attribute__((unused)) int m2sdr_get_ptp_discipline_control(struct m2sdr_dev *dev, uint32_t *control)
{
#if defined(CSR_PTP_DISCIPLINE_CONTROL_ADDR)
    if (!dev || !control)
        return M2SDR_ERR_INVAL;

    if (m2sdr_reg_read(dev, CSR_PTP_DISCIPLINE_CONTROL_ADDR, control) != 0)
        return M2SDR_ERR_IO;

    return M2SDR_ERR_OK;
#else
    (void)dev;
    (void)control;
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

static __attribute__((unused)) int m2sdr_write_ptp_discipline_control(struct m2sdr_dev *dev, bool enable, bool holdover)
{
#if defined(CSR_PTP_DISCIPLINE_CONTROL_ADDR) && \
    defined(CSR_PTP_DISCIPLINE_CONTROL_ENABLE_OFFSET) && \
    defined(CSR_PTP_DISCIPLINE_CONTROL_ENABLE_SIZE) && \
    defined(CSR_PTP_DISCIPLINE_CONTROL_HOLDOVER_OFFSET) && \
    defined(CSR_PTP_DISCIPLINE_CONTROL_HOLDOVER_SIZE)
    uint32_t control = 0;

    if (!dev)
        return M2SDR_ERR_INVAL;

    control |= ((enable ? 1u : 0u) & ((1u << CSR_PTP_DISCIPLINE_CONTROL_ENABLE_SIZE) - 1u))
        << CSR_PTP_DISCIPLINE_CONTROL_ENABLE_OFFSET;
    control |= ((holdover ? 1u : 0u) & ((1u << CSR_PTP_DISCIPLINE_CONTROL_HOLDOVER_SIZE) - 1u))
        << CSR_PTP_DISCIPLINE_CONTROL_HOLDOVER_OFFSET;

    if (m2sdr_reg_write(dev, CSR_PTP_DISCIPLINE_CONTROL_ADDR, control) != 0)
        return M2SDR_ERR_IO;

    return M2SDR_ERR_OK;
#else
    (void)dev;
    (void)enable;
    (void)holdover;
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

static __attribute__((unused)) int m2sdr_get_ptp_clock10_control(struct m2sdr_dev *dev, uint32_t *control)
{
#if defined(CSR_PTP_CLK10_DISCIPLINE_CONTROL_ADDR)
    if (!dev || !control)
        return M2SDR_ERR_INVAL;

    if (m2sdr_reg_read(dev, CSR_PTP_CLK10_DISCIPLINE_CONTROL_ADDR, control) != 0)
        return M2SDR_ERR_IO;

    return M2SDR_ERR_OK;
#else
    (void)dev;
    (void)control;
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

static __attribute__((unused)) int m2sdr_write_ptp_clock10_control(
    struct m2sdr_dev *dev,
    bool enable,
    bool holdover,
    bool invert,
    bool align,
    bool clear_counters)
{
#if defined(CSR_PTP_CLK10_DISCIPLINE_CONTROL_ADDR)
    uint32_t control = 0;

    if (!dev)
        return M2SDR_ERR_INVAL;

    /*
     * Rebuild the whole control word on every write. "align" and
     * "clear_counters" are pulse bits, while enable/holdover/invert are
     * persistent ownership policy for the clk10 MMCM loop.
     */
#ifdef CSR_PTP_CLK10_DISCIPLINE_CONTROL_ENABLE_OFFSET
    control |= ((enable ? 1u : 0u) & ((1u << CSR_PTP_CLK10_DISCIPLINE_CONTROL_ENABLE_SIZE) - 1u))
        << CSR_PTP_CLK10_DISCIPLINE_CONTROL_ENABLE_OFFSET;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_CONTROL_HOLDOVER_OFFSET
    control |= ((holdover ? 1u : 0u) & ((1u << CSR_PTP_CLK10_DISCIPLINE_CONTROL_HOLDOVER_SIZE) - 1u))
        << CSR_PTP_CLK10_DISCIPLINE_CONTROL_HOLDOVER_OFFSET;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_CONTROL_INVERT_OFFSET
    control |= ((invert ? 1u : 0u) & ((1u << CSR_PTP_CLK10_DISCIPLINE_CONTROL_INVERT_SIZE) - 1u))
        << CSR_PTP_CLK10_DISCIPLINE_CONTROL_INVERT_OFFSET;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_CONTROL_ALIGN_OFFSET
    control |= ((align ? 1u : 0u) & ((1u << CSR_PTP_CLK10_DISCIPLINE_CONTROL_ALIGN_SIZE) - 1u))
        << CSR_PTP_CLK10_DISCIPLINE_CONTROL_ALIGN_OFFSET;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_CONTROL_CLEAR_COUNTERS_OFFSET
    control |= ((clear_counters ? 1u : 0u) & ((1u << CSR_PTP_CLK10_DISCIPLINE_CONTROL_CLEAR_COUNTERS_SIZE) - 1u))
        << CSR_PTP_CLK10_DISCIPLINE_CONTROL_CLEAR_COUNTERS_OFFSET;
#endif

    if (m2sdr_reg_write(dev, CSR_PTP_CLK10_DISCIPLINE_CONTROL_ADDR, control) != 0)
        return M2SDR_ERR_IO;

    return M2SDR_ERR_OK;
#else
    (void)dev;
    (void)enable;
    (void)holdover;
    (void)invert;
    (void)align;
    (void)clear_counters;
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

/* Read the board identifier memory into a caller-provided string buffer. */
static int m2sdr_read_identifier_mem(struct m2sdr_dev *dev, char *buf, size_t len)
{
    size_t i;
    size_t max;

    if (!dev || !buf || len == 0)
        return M2SDR_ERR_INVAL;

    max = len - 1;
    if (max > M2SDR_IDENT_MAX - 1)
        max = M2SDR_IDENT_MAX - 1;

    for (i = 0; i < max; i++) {
        uint32_t value = 0;

        if (m2sdr_reg_read(dev, CSR_IDENTIFIER_MEM_BASE + 4 * i, &value) != 0)
            return M2SDR_ERR_IO;
        if (!m2sdr_identifier_char_is_valid(value)) {
            buf[0] = '\0';
            return M2SDR_ERR_IO;
        }

        buf[i] = (char)(value & 0xff);
        if (buf[i] == '\0')
            break;
    }

    buf[max] = '\0';
    m2sdr_trim_nl(buf);
    return M2SDR_ERR_OK;
}

/* Fill the public transport/path description from the active backend state. */
static void m2sdr_fill_transport_info(struct m2sdr_dev *dev, struct m2sdr_devinfo *info)
{
    if (dev->transport == M2SDR_TRANSPORT_LITEPCIE) {
        snprintf(info->transport, sizeof(info->transport), "litepcie");
        snprintf(info->path, sizeof(info->path), "%s", dev->device_path);
    } else if (dev->transport == M2SDR_TRANSPORT_LITEETH) {
        snprintf(info->transport, sizeof(info->transport), "liteeth");
        snprintf(info->path, sizeof(info->path), "%s:%u", dev->eth_ip, (unsigned)dev->eth_port);
    }
}

/* Probe one candidate identifier and return its public metadata. */
static int m2sdr_probe_discovered_one(const struct m2sdr_device_addr *addr,
                                      struct m2sdr_discovered_device *entry)
{
    struct m2sdr_dev *dev = NULL;
    int rc;

    if (!addr || !entry)
        return M2SDR_ERR_INVAL;

    rc = m2sdr_open(&dev, addr->identifier);
    if (rc != M2SDR_ERR_OK)
        return rc;

    memset(entry, 0, sizeof(*entry));
    entry->addr = *addr;
    rc = m2sdr_get_device_info(dev, &entry->info);
    m2sdr_close(dev);
    return rc;
}

static void m2sdr_discovery_resolved_config(const struct m2sdr_discovery_config *config,
                                            struct m2sdr_discovery_config *resolved)
{
    m2sdr_discovery_config_init(resolved);
    if (!config)
        return;

    resolved->enable_pcie = config->enable_pcie;
    resolved->enable_liteeth = config->enable_liteeth;
    resolved->pcie_first = config->pcie_first;
    resolved->pcie_count = config->pcie_count;
    resolved->liteeth_targets = config->liteeth_targets ?
        config->liteeth_targets : M2SDR_DISCOVERY_DEFAULT_ETH_TARGETS;
    resolved->liteeth_port = config->liteeth_port ?
        config->liteeth_port : M2SDR_DISCOVERY_DEFAULT_ETH_PORT;
}

static int m2sdr_discovery_target_exists(const struct m2sdr_device_addr *targets,
                                         size_t count,
                                         const char *identifier)
{
    for (size_t i = 0; i < count; i++) {
        if (strcmp(targets[i].identifier, identifier) == 0)
            return 1;
    }
    return 0;
}

static int m2sdr_discovery_add_target(struct m2sdr_device_addr *targets,
                                      size_t max,
                                      size_t *count,
                                      const char *candidate)
{
    struct m2sdr_device_addr addr;
    int rc;

    if (!targets || !count || !candidate)
        return M2SDR_ERR_INVAL;

    rc = m2sdr_resolve_device_identifier(candidate, &addr);
    if (rc != M2SDR_ERR_OK)
        return rc;

    if (m2sdr_discovery_target_exists(targets, *count, addr.identifier))
        return M2SDR_ERR_OK;

    if (*count >= max)
        return M2SDR_ERR_RANGE;

    targets[*count] = addr;
    (*count)++;
    return M2SDR_ERR_OK;
}

static int m2sdr_discovery_add_eth_target(struct m2sdr_device_addr *targets,
                                          size_t max,
                                          size_t *count,
                                          const char *target,
                                          uint16_t default_port)
{
    char candidate[M2SDR_DEVICE_STR_MAX];
    const char *body = target;

    if (!target || !target[0])
        return M2SDR_ERR_OK;
    if (!strncmp(body, "eth:", 4))
        body += 4;

    if (strchr(body, ':')) {
        if (snprintf(candidate, sizeof(candidate), "eth:%s", body) >= (int)sizeof(candidate))
            return M2SDR_ERR_PARSE;
    } else {
        if (snprintf(candidate, sizeof(candidate), "eth:%s:%u",
                     body, (unsigned)default_port) >= (int)sizeof(candidate))
            return M2SDR_ERR_PARSE;
    }

    return m2sdr_discovery_add_target(targets, max, count, candidate);
}

static int m2sdr_discovery_add_eth_targets(struct m2sdr_device_addr *targets,
                                           size_t max,
                                           size_t *count,
                                           const char *target_list,
                                           uint16_t default_port)
{
    const char *p = target_list;

    if (!target_list || !target_list[0])
        return M2SDR_ERR_OK;

    while (*p) {
        char item[M2SDR_DEVICE_STR_MAX];
        size_t len = 0;
        int rc;

        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' ||
               *p == ',' || *p == ';')
            p++;
        while (p[len] && p[len] != ',' && p[len] != ';')
            len++;
        while (len > 0 &&
               (p[len - 1] == ' ' || p[len - 1] == '\t' ||
                p[len - 1] == '\r' || p[len - 1] == '\n'))
            len--;

        if (len >= sizeof(item))
            return M2SDR_ERR_PARSE;
        if (len > 0) {
            memcpy(item, p, len);
            item[len] = '\0';
            rc = m2sdr_discovery_add_eth_target(targets, max, count,
                                                item, default_port);
            if (rc != M2SDR_ERR_OK)
                return rc;
        }
        p += strcspn(p, ",;");
    }

    return M2SDR_ERR_OK;
}

/* Version / Lifetime */
/*--------------------*/

/* Return a short static string for a libm2sdr status code. */
const char *m2sdr_strerror(int err)
{
    return m2sdr_err_str(err);
}

/* Report the library API/ABI/version tuple compiled into this build. */
void m2sdr_get_version(struct m2sdr_version *ver)
{
    if (!ver)
        return;

    ver->api         = M2SDR_API_VERSION;
    ver->abi         = M2SDR_ABI_VERSION;
    ver->version_str = M2SDR_VERSION_STRING;
}

/* Open a device using either the PCIe or LiteEth backend and return the
 * opaque per-device library state. */
int m2sdr_open(struct m2sdr_dev **dev_out, const char *device_identifier)
{
    struct m2sdr_dev *dev;
    struct m2sdr_device_addr addr;
    int rc;

    if (!dev_out)
        return M2SDR_ERR_INVAL;

    dev = calloc(1, sizeof(*dev));
    if (!dev)
        return M2SDR_ERR_NO_MEM;

    dev->fd = -1;
    pthread_mutex_init(&dev->reg_lock, NULL);

    rc = m2sdr_resolve_device_identifier(device_identifier, &addr);
    if (rc != M2SDR_ERR_OK) {
        free(dev);
        return rc;
    }

    if (addr.transport == M2SDR_TRANSPORT_KIND_LITEPCIE) {
        dev->transport = M2SDR_TRANSPORT_LITEPCIE;
        dev->ops = &m2sdr_litepcie_backend_ops;

        dev->fd = open(addr.path, O_RDWR | O_CLOEXEC);
        if (dev->fd < 0) {
            free(dev);
            return M2SDR_ERR_IO;
        }

        snprintf(dev->device_path, sizeof(dev->device_path), "%s", addr.path);
    } else {
        char port_str[16];

        dev->transport = M2SDR_TRANSPORT_LITEETH;
        dev->ops = &m2sdr_liteeth_backend_ops;

        snprintf(port_str, sizeof(port_str), "%u", (unsigned)addr.port);
        /* Etherbone owns the actual network connection; libm2sdr keeps only
         * the resolved address tuple plus the opaque handle. */
        dev->eb = eb_connect(addr.ip, port_str, 1);
        if (!dev->eb) {
            free(dev);
            return M2SDR_ERR_IO;
        }
        if (eb_set_timeout(dev->eb, M2SDR_LITEETH_CONTROL_TIMEOUT_MS) != EB_ERR_OK) {
            eb_disconnect(&dev->eb);
            free(dev);
            return M2SDR_ERR_IO;
        }
        rc = m2sdr_liteeth_probe_control(dev);
        if (rc != M2SDR_ERR_OK) {
            eb_disconnect(&dev->eb);
            free(dev);
            return rc;
        }

        snprintf(dev->eth_ip, sizeof(dev->eth_ip), "%s", addr.ip);
        dev->eth_port = addr.port;
    }

    *dev_out = dev;
    return M2SDR_ERR_OK;
}

/* Close a device and release all transport-specific resources it owns. */
void m2sdr_close(struct m2sdr_dev *dev)
{
    if (!dev)
        return;

    m2sdr_stream_cleanup(dev);
    if (dev->fd >= 0) {
        close(dev->fd);
        dev->fd = -1;
    }

    if (dev->udp_inited) {
        liteeth_udp_cleanup(&dev->udp);
        dev->udp_inited = 0;
    }
    if (dev->eb) {
        eb_disconnect(&dev->eb);
        dev->eb = NULL;
    }

    dev->ad9361_phy = NULL;
    free(dev->rf_init_param);
    free(dev->rx_gain_tags);
    m2sdr_gain_cal_free(dev->rx_gain_cal[0]);
    m2sdr_gain_cal_free(dev->rx_gain_cal[1]);
    dev->rf_init_param = NULL;
    pthread_mutex_destroy(&dev->reg_lock);
    free(dev);
}

/* Basic accessors */
/*-----------------*/

/* Read a CSR through the currently-selected backend HAL. */
int m2sdr_reg_read(struct m2sdr_dev *dev, uint32_t addr, uint32_t *val)
{
    if (!dev || !dev->ops || !dev->ops->readl)
        return M2SDR_ERR_INVAL;
    return dev->ops->readl(dev, addr, val);
}

/* Write a CSR through the currently-selected backend HAL. */
int m2sdr_reg_write(struct m2sdr_dev *dev, uint32_t addr, uint32_t val)
{
    if (!dev || !dev->ops || !dev->ops->writel)
        return M2SDR_ERR_INVAL;
    return dev->ops->writel(dev, addr, val);
}

int m2sdr_reg_read_bulk(struct m2sdr_dev *dev, uint32_t addr, uint32_t *vals, size_t count)
{
    if (!dev || !vals || !dev->ops || !dev->ops->readl)
        return M2SDR_ERR_INVAL;
    if (count == 0)
        return M2SDR_ERR_OK;
    if (dev->ops->readl_bulk)
        return dev->ops->readl_bulk(dev, addr, vals, count);

    for (size_t i = 0; i < count; i++) {
        int rc = dev->ops->readl(dev, addr + (uint32_t)(4 * i), &vals[i]);
        if (rc != M2SDR_ERR_OK)
            return rc;
    }
    return M2SDR_ERR_OK;
}

int m2sdr_reg_write_bulk(struct m2sdr_dev *dev, uint32_t addr, const uint32_t *vals, size_t count)
{
    if (!dev || !vals || !dev->ops || !dev->ops->writel)
        return M2SDR_ERR_INVAL;
    if (count == 0)
        return M2SDR_ERR_OK;
    if (dev->ops->writel_bulk)
        return dev->ops->writel_bulk(dev, addr, vals, count);

    for (size_t i = 0; i < count; i++) {
        int rc = dev->ops->writel(dev, addr + (uint32_t)(4 * i), vals[i]);
        if (rc != M2SDR_ERR_OK)
            return rc;
    }
    return M2SDR_ERR_OK;
}

int m2sdr_sata_pcie_dma_copy(struct m2sdr_dev *dev,
                             enum m2sdr_sata_dma_direction direction,
                             uint64_t sector,
                             uint32_t nsectors,
                             void *buf,
                             int timeout_ms,
                             uint32_t *transferred)
{
    struct litepcie_ioctl_sata_dma m;

    if (transferred)
        *transferred = 0;
    if (!dev || !buf || nsectors == 0)
        return M2SDR_ERR_INVAL;
    if (dev->transport != M2SDR_TRANSPORT_LITEPCIE || dev->fd < 0)
        return M2SDR_ERR_UNSUPPORTED;
    if (direction != M2SDR_SATA_DMA_HOST_TO_DEVICE &&
        direction != M2SDR_SATA_DMA_DEVICE_TO_HOST)
        return M2SDR_ERR_INVAL;

    memset(&m, 0, sizeof(m));
    m.user_addr  = (uint64_t)(uintptr_t)buf;
    m.sector     = sector;
    m.nsectors   = nsectors;
    m.timeout_ms = timeout_ms;
    m.direction  = (direction == M2SDR_SATA_DMA_HOST_TO_DEVICE) ?
        LITEPCIE_SATA_DMA_HOST_TO_DEVICE : LITEPCIE_SATA_DMA_DEVICE_TO_HOST;

    if (ioctl(dev->fd, LITEPCIE_IOCTL_SATA_DMA, &m) < 0) {
        int saved_errno = errno;
        if (transferred)
            *transferred = m.transferred;
        if (saved_errno == ENOTTY || saved_errno == ENODEV || saved_errno == ENOSYS)
            return M2SDR_ERR_UNSUPPORTED;
        if (saved_errno == ETIMEDOUT)
            return M2SDR_ERR_TIMEOUT;
        if (saved_errno == EINVAL || saved_errno == EFAULT)
            return M2SDR_ERR_INVAL;
        if (saved_errno == ENOMEM)
            return M2SDR_ERR_NO_MEM;
        return M2SDR_ERR_IO;
    }

    if (transferred)
        *transferred = m.transferred;
    if (m.status == -ETIMEDOUT)
        return M2SDR_ERR_TIMEOUT;
    if (m.status)
        return M2SDR_ERR_IO;
    return M2SDR_ERR_OK;
}

/* Legacy escape hatches kept for Soapy and advanced utilities. */
/* Return the underlying PCIe file descriptor when available. */
int m2sdr_get_fd(struct m2sdr_dev *dev)
{
    if (!dev || dev->transport != M2SDR_TRANSPORT_LITEPCIE)
        return -1;
    return dev->fd;
}

/* Return the raw backend handle used by advanced integrations. */
void *m2sdr_get_eb_handle(struct m2sdr_dev *dev)
{
    if (!dev || dev->transport != M2SDR_TRANSPORT_LITEETH)
        return NULL;

    return dev->eb;
}

int m2sdr_get_transport(struct m2sdr_dev *dev, enum m2sdr_transport_kind *transport)
{
    if (!dev || !transport)
        return M2SDR_ERR_INVAL;

    switch (dev->transport) {
    case M2SDR_TRANSPORT_LITEPCIE:
        *transport = M2SDR_TRANSPORT_KIND_LITEPCIE;
        return M2SDR_ERR_OK;
    case M2SDR_TRANSPORT_LITEETH:
        *transport = M2SDR_TRANSPORT_KIND_LITEETH;
        return M2SDR_ERR_OK;
    default:
        *transport = M2SDR_TRANSPORT_KIND_UNKNOWN;
        return M2SDR_ERR_STATE;
    }
}

/* Return the raw backend handle used by advanced integrations.
 * This is kept for backward compatibility; prefer m2sdr_get_fd() and
 * m2sdr_get_eb_handle() in new code. */
void *m2sdr_get_handle(struct m2sdr_dev *dev)
{
    if (!dev)
        return NULL;

    if (dev->transport == M2SDR_TRANSPORT_LITEPCIE)
        return (void *)(intptr_t)dev->fd;
    if (dev->transport == M2SDR_TRANSPORT_LITEETH)
        return dev->eb;
    return NULL;
}

/* Discovery / Identification */
/*----------------------------*/

/* Read stable board identity fields from an already-open device. */
int m2sdr_get_device_info(struct m2sdr_dev *dev, struct m2sdr_devinfo *info)
{
    uint64_t dna = 0;
    int rc;

    if (!dev || !info)
        return M2SDR_ERR_INVAL;

    memset(info, 0, sizeof(*info));
    m2sdr_fill_transport_info(dev, info);

#ifdef CSR_IDENTIFIER_MEM_BASE
    rc = m2sdr_read_identifier_mem(dev, info->identification, sizeof(info->identification));
    if (rc != M2SDR_ERR_OK)
        return rc;
#endif

    /* The DNA-derived serial is the most stable identity exposed by current
     * gateware, so use it when available. */
    if (m2sdr_get_fpga_dna(dev, &dna) == M2SDR_ERR_OK)
        snprintf(info->serial, sizeof(info->serial), "%llx", (unsigned long long)dna);

    return M2SDR_ERR_OK;
}

void m2sdr_discovery_config_init(struct m2sdr_discovery_config *config)
{
    if (!config)
        return;

    memset(config, 0, sizeof(*config));
    config->enable_pcie = true;
    config->enable_liteeth = true;
    config->pcie_first = M2SDR_DISCOVERY_DEFAULT_PCIE_FIRST;
    config->pcie_count = M2SDR_DISCOVERY_DEFAULT_PCIE_COUNT;
    config->liteeth_targets = M2SDR_DISCOVERY_DEFAULT_ETH_TARGETS;
    config->liteeth_port = M2SDR_DISCOVERY_DEFAULT_ETH_PORT;
}

int m2sdr_get_discovery_targets(const struct m2sdr_discovery_config *config,
                                struct m2sdr_device_addr *targets,
                                size_t max,
                                size_t *count)
{
    struct m2sdr_discovery_config resolved;
    size_t found = 0;
    int rc;

    if (!targets || !count)
        return M2SDR_ERR_INVAL;

    *count = 0;
    m2sdr_discovery_resolved_config(config, &resolved);

    if (resolved.enable_pcie) {
        for (unsigned i = 0; i < resolved.pcie_count; i++) {
            char dev_id[64];
            unsigned index = resolved.pcie_first + i;

            /* Match the historical expectation that boards enumerate as a
             * small, fixed /dev/m2sdrN set instead of walking sysfs. */
            if (snprintf(dev_id, sizeof(dev_id), "pcie:/dev/m2sdr%u", index) >= (int)sizeof(dev_id))
                return M2SDR_ERR_PARSE;
            rc = m2sdr_discovery_add_target(targets, max, &found, dev_id);
            if (rc != M2SDR_ERR_OK)
                return rc;
        }
    }

    if (resolved.enable_liteeth) {
        rc = m2sdr_discovery_add_eth_targets(targets, max, &found,
                                             resolved.liteeth_targets,
                                             resolved.liteeth_port);
        if (rc != M2SDR_ERR_OK)
            return rc;
    }

    *count = found;
    return M2SDR_ERR_OK;
}

int m2sdr_get_device_list_ex(const struct m2sdr_discovery_config *config,
                             struct m2sdr_discovered_device *list,
                             size_t max,
                             size_t *count)
{
    struct m2sdr_device_addr targets[64];
    size_t target_count = 0;
    size_t found = 0;
    int rc;

    if (!list || !count)
        return M2SDR_ERR_INVAL;

    *count = 0;
    rc = m2sdr_get_discovery_targets(config, targets,
                                     sizeof(targets) / sizeof(targets[0]),
                                     &target_count);
    if (rc != M2SDR_ERR_OK)
        return rc;

    for (size_t i = 0; i < target_count && found < max; i++) {
        if (m2sdr_probe_discovered_one(&targets[i], &list[found]) == M2SDR_ERR_OK)
            found++;
    }

    *count = found;
    return M2SDR_ERR_OK;
}

/* Enumerate the set of reachable devices for the default discovery policy. */
int m2sdr_get_device_list(struct m2sdr_devinfo *list, size_t max, size_t *count)
{
    struct m2sdr_discovered_device discovered[64];
    size_t found = 0;
    int rc;

    if (!list || !count)
        return M2SDR_ERR_INVAL;

    rc = m2sdr_get_device_list_ex(NULL, discovered,
                                  max < (sizeof(discovered) / sizeof(discovered[0])) ?
                                      max : (sizeof(discovered) / sizeof(discovered[0])),
                                  &found);
    if (rc != M2SDR_ERR_OK)
        return rc;

    for (size_t i = 0; i < found; i++)
        list[i] = discovered[i].info;

    *count = found;
    return M2SDR_ERR_OK;
}

/* Read the bitstream capability registers into a structured view. */
int m2sdr_get_capabilities(struct m2sdr_dev *dev, struct m2sdr_capabilities *caps)
{
    uint32_t value = 0;

    if (!dev || !caps)
        return M2SDR_ERR_INVAL;

    if (m2sdr_reg_read(dev, CSR_CAPABILITY_API_VERSION_ADDR, &value) != 0)
        return M2SDR_ERR_IO;
    caps->api_version = value;

    if (m2sdr_reg_read(dev, CSR_CAPABILITY_FEATURES_ADDR, &value) != 0)
        return M2SDR_ERR_IO;
    caps->features = value;

    if (m2sdr_reg_read(dev, CSR_CAPABILITY_BOARD_INFO_ADDR, &value) != 0)
        return M2SDR_ERR_IO;
    caps->board_info = value;

    if (m2sdr_reg_read(dev, CSR_CAPABILITY_PCIE_CONFIG_ADDR, &value) != 0)
        return M2SDR_ERR_IO;
    caps->pcie_config = value;

    if (m2sdr_reg_read(dev, CSR_CAPABILITY_ETH_CONFIG_ADDR, &value) != 0)
        return M2SDR_ERR_IO;
    caps->eth_config = value;

    if (m2sdr_reg_read(dev, CSR_CAPABILITY_SATA_CONFIG_ADDR, &value) != 0)
        return M2SDR_ERR_IO;
    caps->sata_config = value;

    return M2SDR_ERR_OK;
}

/* The version CSRs sit at fixed offsets after the six original capability CSRs (appended so those
 * never move), so a libm2sdr built against an older image's headers still finds them on a newer
 * image. */
#if defined(CSR_CAPABILITY_BASE) && !defined(CSR_CAPABILITY_GATEWARE_VERSION_ADDR)
#define CSR_CAPABILITY_GATEWARE_VERSION_ADDR         (CSR_CAPABILITY_BASE + 0x18L)
#define CSR_CAPABILITY_GIT_HASH_ADDR                 (CSR_CAPABILITY_BASE + 0x1cL)
#define CSR_CAPABILITY_BUILD_INFO_ADDR               (CSR_CAPABILITY_BASE + 0x20L)
#define CSR_CAPABILITY_BUILD_TIME_ADDR               (CSR_CAPABILITY_BASE + 0x24L)
#define CSR_CAPABILITY_GATEWARE_VERSION_PATCH_OFFSET 0
#define CSR_CAPABILITY_GATEWARE_VERSION_MINOR_OFFSET 8
#define CSR_CAPABILITY_GATEWARE_VERSION_MAJOR_OFFSET 16
#define CSR_CAPABILITY_BUILD_INFO_GIT_DIRTY_OFFSET   0
#endif

int m2sdr_get_gateware_version(struct m2sdr_dev *dev, struct m2sdr_gateware_version *version)
{
    if (!dev || !version)
        return M2SDR_ERR_INVAL;
    memset(version, 0, sizeof(*version));
#if defined(CSR_CAPABILITY_GATEWARE_VERSION_ADDR)
    /* Older images have no CSR here: the capability bank reads 0 for an unused address. */
    uint32_t v = 0, hash = 0, info = 0, t = 0;
    if (m2sdr_reg_read(dev, CSR_CAPABILITY_GATEWARE_VERSION_ADDR, &v) != 0 ||
        m2sdr_reg_read(dev, CSR_CAPABILITY_GIT_HASH_ADDR, &hash) != 0 ||
        m2sdr_reg_read(dev, CSR_CAPABILITY_BUILD_INFO_ADDR, &info) != 0 ||
        m2sdr_reg_read(dev, CSR_CAPABILITY_BUILD_TIME_ADDR, &t) != 0)
        return M2SDR_ERR_IO;
    if (v == 0)
        return M2SDR_ERR_OK;
    version->known      = true;
    version->version    = v;
    version->major      = (uint16_t)(v >> CSR_CAPABILITY_GATEWARE_VERSION_MAJOR_OFFSET);
    version->minor      = (uint8_t)(v >> CSR_CAPABILITY_GATEWARE_VERSION_MINOR_OFFSET);
    version->patch      = (uint8_t)(v >> CSR_CAPABILITY_GATEWARE_VERSION_PATCH_OFFSET);
    version->git_hash   = hash;
    version->git_dirty  = ((info >> CSR_CAPABILITY_BUILD_INFO_GIT_DIRTY_OFFSET) & 1u) != 0;
    version->build_time = t;
#endif
    return M2SDR_ERR_OK;
}

/* Return the FPGA identifier string directly from the identifier memory. */
int m2sdr_get_identifier(struct m2sdr_dev *dev, char *buf, size_t len)
{
    if (!dev || !buf || len == 0)
        return M2SDR_ERR_INVAL;

#ifdef CSR_IDENTIFIER_MEM_BASE
    return m2sdr_read_identifier_mem(dev, buf, len);
#else
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

/* Board information */
/*-------------------*/

/* Read the FPGA git hash when the current gateware exposes it. */
int m2sdr_get_fpga_git_hash(struct m2sdr_dev *dev, uint32_t *hash)
{
    if (!dev || !hash)
        return M2SDR_ERR_INVAL;

#ifdef CSR_GIT_BASE
    if (m2sdr_reg_read(dev, CSR_GIT_BASE, hash) != 0)
        return M2SDR_ERR_IO;
    return M2SDR_ERR_OK;
#else
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

/* Reserved placeholder for future clock metadata reporting. */
int m2sdr_get_clock_info(struct m2sdr_dev *dev, struct m2sdr_clock_info *info)
{
    if (!dev || !info)
        return M2SDR_ERR_INVAL;

    return M2SDR_ERR_UNSUPPORTED;
}

int m2sdr_get_ptp_discipline_config(struct m2sdr_dev *dev, struct m2sdr_ptp_discipline_config *cfg)
{
#if defined(CSR_PTP_DISCIPLINE_CONTROL_ADDR)
    bool has_eth_ptp = false;
    uint32_t control = 0;
    uint32_t value = 0;
    int ret = 0;

    if (!dev || !cfg)
        return M2SDR_ERR_INVAL;

    memset(cfg, 0, sizeof(*cfg));

    ret = m2sdr_has_eth_ptp(dev, &has_eth_ptp);
    if (ret != M2SDR_ERR_OK)
        return ret;
    if (!has_eth_ptp)
        return M2SDR_ERR_UNSUPPORTED;

    ret = m2sdr_get_ptp_discipline_control(dev, &control);
    if (ret != M2SDR_ERR_OK)
        return ret;

#if defined(CSR_PTP_DISCIPLINE_CONTROL_ENABLE_OFFSET) && defined(CSR_PTP_DISCIPLINE_CONTROL_ENABLE_SIZE)
    cfg->enable = ((control >> CSR_PTP_DISCIPLINE_CONTROL_ENABLE_OFFSET) &
        ((1u << CSR_PTP_DISCIPLINE_CONTROL_ENABLE_SIZE) - 1u)) != 0;
#endif
#if defined(CSR_PTP_DISCIPLINE_CONTROL_HOLDOVER_OFFSET) && defined(CSR_PTP_DISCIPLINE_CONTROL_HOLDOVER_SIZE)
    cfg->holdover = ((control >> CSR_PTP_DISCIPLINE_CONTROL_HOLDOVER_OFFSET) &
        ((1u << CSR_PTP_DISCIPLINE_CONTROL_HOLDOVER_SIZE) - 1u)) != 0;
#endif

#ifdef CSR_PTP_DISCIPLINE_UPDATE_CYCLES_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_DISCIPLINE_UPDATE_CYCLES_ADDR, &cfg->update_cycles) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_DISCIPLINE_COARSE_THRESHOLD_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_DISCIPLINE_COARSE_THRESHOLD_ADDR, &cfg->coarse_threshold_ns) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_DISCIPLINE_PHASE_THRESHOLD_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_DISCIPLINE_PHASE_THRESHOLD_ADDR, &cfg->phase_threshold_ns) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_DISCIPLINE_LOCK_WINDOW_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_DISCIPLINE_LOCK_WINDOW_ADDR, &cfg->lock_window_ns) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_DISCIPLINE_UNLOCK_MISSES_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_DISCIPLINE_UNLOCK_MISSES_ADDR, &cfg->unlock_misses) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_DISCIPLINE_COARSE_CONFIRM_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_DISCIPLINE_COARSE_CONFIRM_ADDR, &cfg->coarse_confirm) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_DISCIPLINE_PHASE_STEP_SHIFT_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_DISCIPLINE_PHASE_STEP_SHIFT_ADDR, &value) != 0)
        return M2SDR_ERR_IO;
    cfg->phase_step_shift = (uint8_t)value;
#endif
#ifdef CSR_PTP_DISCIPLINE_PHASE_STEP_MAX_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_DISCIPLINE_PHASE_STEP_MAX_ADDR, &cfg->phase_step_max_ns) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_DISCIPLINE_TRIM_LIMIT_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_DISCIPLINE_TRIM_LIMIT_ADDR, &cfg->trim_limit) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_DISCIPLINE_P_GAIN_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_DISCIPLINE_P_GAIN_ADDR, &value) != 0)
        return M2SDR_ERR_IO;
    cfg->p_gain = (uint16_t)value;
#endif

    return M2SDR_ERR_OK;
#else
    (void)dev;
    (void)cfg;
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

int m2sdr_set_ptp_discipline_config(struct m2sdr_dev *dev, const struct m2sdr_ptp_discipline_config *cfg)
{
#if defined(CSR_PTP_DISCIPLINE_CONTROL_ADDR)
    bool has_eth_ptp = false;
    int ret = 0;

    if (!dev || !cfg)
        return M2SDR_ERR_INVAL;

    ret = m2sdr_has_eth_ptp(dev, &has_eth_ptp);
    if (ret != M2SDR_ERR_OK)
        return ret;
    if (!has_eth_ptp)
        return M2SDR_ERR_UNSUPPORTED;

    if (cfg->phase_step_shift > 63u)
        return M2SDR_ERR_RANGE;

#ifdef CSR_PTP_DISCIPLINE_UPDATE_CYCLES_ADDR
    if (m2sdr_reg_write(dev, CSR_PTP_DISCIPLINE_UPDATE_CYCLES_ADDR, cfg->update_cycles) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_DISCIPLINE_COARSE_THRESHOLD_ADDR
    if (m2sdr_reg_write(dev, CSR_PTP_DISCIPLINE_COARSE_THRESHOLD_ADDR, cfg->coarse_threshold_ns) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_DISCIPLINE_PHASE_THRESHOLD_ADDR
    if (m2sdr_reg_write(dev, CSR_PTP_DISCIPLINE_PHASE_THRESHOLD_ADDR, cfg->phase_threshold_ns) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_DISCIPLINE_LOCK_WINDOW_ADDR
    if (m2sdr_reg_write(dev, CSR_PTP_DISCIPLINE_LOCK_WINDOW_ADDR, cfg->lock_window_ns) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_DISCIPLINE_UNLOCK_MISSES_ADDR
    if (m2sdr_reg_write(dev, CSR_PTP_DISCIPLINE_UNLOCK_MISSES_ADDR, cfg->unlock_misses) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_DISCIPLINE_COARSE_CONFIRM_ADDR
    if (m2sdr_reg_write(dev, CSR_PTP_DISCIPLINE_COARSE_CONFIRM_ADDR, cfg->coarse_confirm) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_DISCIPLINE_PHASE_STEP_SHIFT_ADDR
    if (m2sdr_reg_write(dev, CSR_PTP_DISCIPLINE_PHASE_STEP_SHIFT_ADDR, cfg->phase_step_shift) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_DISCIPLINE_PHASE_STEP_MAX_ADDR
    if (m2sdr_reg_write(dev, CSR_PTP_DISCIPLINE_PHASE_STEP_MAX_ADDR, cfg->phase_step_max_ns) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_DISCIPLINE_TRIM_LIMIT_ADDR
    if (m2sdr_reg_write(dev, CSR_PTP_DISCIPLINE_TRIM_LIMIT_ADDR, cfg->trim_limit) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_DISCIPLINE_P_GAIN_ADDR
    if (m2sdr_reg_write(dev, CSR_PTP_DISCIPLINE_P_GAIN_ADDR, cfg->p_gain) != 0)
        return M2SDR_ERR_IO;
#endif

    return m2sdr_write_ptp_discipline_control(dev, cfg->enable, cfg->holdover);
#else
    (void)dev;
    (void)cfg;
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

int m2sdr_clear_ptp_counters(struct m2sdr_dev *dev)
{
#if defined(CSR_PTP_DISCIPLINE_CLEAR_COUNTERS_ADDR)
    bool has_eth_ptp = false;
    int ret = 0;

    if (!dev)
        return M2SDR_ERR_INVAL;

    ret = m2sdr_has_eth_ptp(dev, &has_eth_ptp);
    if (ret != M2SDR_ERR_OK)
        return ret;
    if (!has_eth_ptp)
        return M2SDR_ERR_UNSUPPORTED;

    if (m2sdr_reg_write(dev, CSR_PTP_DISCIPLINE_CLEAR_COUNTERS_ADDR, 1) != 0)
        return M2SDR_ERR_IO;

    return M2SDR_ERR_OK;
#else
    (void)dev;
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

/* Read the current Ethernet PTP and time-discipline status when available. */
int m2sdr_get_ptp_status(struct m2sdr_dev *dev, struct m2sdr_ptp_status *status)
{
#if defined(CSR_ETH_PTP_MASTER_IP_ADDR) && defined(CSR_PTP_DISCIPLINE_STATUS_ADDR)
    bool has_eth_ptp = false;
    uint32_t reg = 0;
    uint32_t value = 0;
    int ret = 0;

    if (!dev || !status)
        return M2SDR_ERR_INVAL;

    memset(status, 0, sizeof(*status));

    ret = m2sdr_has_eth_ptp(dev, &has_eth_ptp);
    if (ret != M2SDR_ERR_OK)
        return ret;
    if (!has_eth_ptp)
        return M2SDR_ERR_UNSUPPORTED;

    if (m2sdr_reg_read(dev, CSR_PTP_DISCIPLINE_STATUS_ADDR, &reg) != 0)
        return M2SDR_ERR_IO;
    status->enabled = ((reg >> CSR_PTP_DISCIPLINE_STATUS_ENABLE_OFFSET) &
        ((1u << CSR_PTP_DISCIPLINE_STATUS_ENABLE_SIZE) - 1u)) != 0;
    status->active = ((reg >> CSR_PTP_DISCIPLINE_STATUS_ACTIVE_OFFSET) &
        ((1u << CSR_PTP_DISCIPLINE_STATUS_ACTIVE_SIZE) - 1u)) != 0;
    status->ptp_locked = ((reg >> CSR_PTP_DISCIPLINE_STATUS_PTP_LOCKED_OFFSET) &
        ((1u << CSR_PTP_DISCIPLINE_STATUS_PTP_LOCKED_SIZE) - 1u)) != 0;
    status->time_locked = ((reg >> CSR_PTP_DISCIPLINE_STATUS_TIME_LOCKED_OFFSET) &
        ((1u << CSR_PTP_DISCIPLINE_STATUS_TIME_LOCKED_SIZE) - 1u)) != 0;
    status->holdover = ((reg >> CSR_PTP_DISCIPLINE_STATUS_HOLDOVER_OFFSET) &
        ((1u << CSR_PTP_DISCIPLINE_STATUS_HOLDOVER_SIZE) - 1u)) != 0;
    status->state = (uint8_t)((reg >> CSR_PTP_DISCIPLINE_STATUS_STATE_OFFSET) &
        ((1u << CSR_PTP_DISCIPLINE_STATUS_STATE_SIZE) - 1u));

    if (m2sdr_reg_read(dev, CSR_ETH_PTP_MASTER_IP_ADDR, &status->master_ip) != 0)
        return M2SDR_ERR_IO;
    if (m2sdr_reg_read(dev, CSR_PTP_DISCIPLINE_TIME_INC_ADDR, &status->time_inc) != 0)
        return M2SDR_ERR_IO;
#if defined(CSR_PTP_DISCIPLINE_LAST_ERROR_ADDR) && \
    defined(CSR_PTP_DISCIPLINE_LAST_PTP_TIME_ADDR) && \
    defined(CSR_PTP_DISCIPLINE_LAST_LOCAL_TIME_ADDR)
    ret = m2sdr_read_ptp_last_sample(
        dev,
        &status->last_error_ns,
        &status->last_ptp_time_ns,
        &status->last_local_time_ns);
    if (ret != M2SDR_ERR_OK)
        return ret;
#else
#ifdef CSR_PTP_DISCIPLINE_LAST_ERROR_ADDR
    uint64_t u64 = 0;

    if (m2sdr_read_reg_u64(dev, CSR_PTP_DISCIPLINE_LAST_ERROR_ADDR, &u64) != 0)
        return M2SDR_ERR_IO;
    status->last_error_ns = (int64_t)u64;
#endif
#ifdef CSR_PTP_DISCIPLINE_LAST_PTP_TIME_ADDR
    if (m2sdr_read_reg_u64(dev, CSR_PTP_DISCIPLINE_LAST_PTP_TIME_ADDR, &status->last_ptp_time_ns) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_DISCIPLINE_LAST_LOCAL_TIME_ADDR
    if (m2sdr_read_reg_u64(dev, CSR_PTP_DISCIPLINE_LAST_LOCAL_TIME_ADDR, &status->last_local_time_ns) != 0)
        return M2SDR_ERR_IO;
#endif
#endif
#ifdef CSR_PTP_IDENTITY_LOCAL_CLOCK_ID_ADDR
    if (m2sdr_read_reg_u64(dev, CSR_PTP_IDENTITY_LOCAL_CLOCK_ID_ADDR, &status->local_port.clock_id) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_IDENTITY_LOCAL_PORT_NUMBER_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_IDENTITY_LOCAL_PORT_NUMBER_ADDR, &value) != 0)
        return M2SDR_ERR_IO;
    status->local_port.port_number = (uint16_t)value;
#endif
#ifdef CSR_PTP_IDENTITY_MASTER_CLOCK_ID_ADDR
    if (m2sdr_read_reg_u64(dev, CSR_PTP_IDENTITY_MASTER_CLOCK_ID_ADDR, &status->master_port.clock_id) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_IDENTITY_MASTER_PORT_NUMBER_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_IDENTITY_MASTER_PORT_NUMBER_ADDR, &value) != 0)
        return M2SDR_ERR_IO;
    status->master_port.port_number = (uint16_t)value;
#endif
#ifdef CSR_PTP_IDENTITY_UPDATE_COUNT_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_IDENTITY_UPDATE_COUNT_ADDR, &status->identity_updates) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_DISCIPLINE_COARSE_STEPS_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_DISCIPLINE_COARSE_STEPS_ADDR, &status->coarse_steps) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_DISCIPLINE_PHASE_STEPS_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_DISCIPLINE_PHASE_STEPS_ADDR, &status->phase_steps) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_DISCIPLINE_RATE_UPDATES_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_DISCIPLINE_RATE_UPDATES_ADDR, &status->rate_updates) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_DISCIPLINE_PTP_LOCK_LOSSES_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_DISCIPLINE_PTP_LOCK_LOSSES_ADDR, &status->ptp_lock_losses) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_DISCIPLINE_TIME_LOCK_MISSES_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_DISCIPLINE_TIME_LOCK_MISSES_ADDR, &status->time_lock_misses) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_DISCIPLINE_TIME_LOCK_MISS_COUNT_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_DISCIPLINE_TIME_LOCK_MISS_COUNT_ADDR, &status->time_lock_miss_count) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_DISCIPLINE_TIME_LOCK_LOSSES_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_DISCIPLINE_TIME_LOCK_LOSSES_ADDR, &status->time_lock_losses) != 0)
        return M2SDR_ERR_IO;
#endif
    return M2SDR_ERR_OK;
#else
    (void)dev;
    (void)status;
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

int m2sdr_get_ptp_clock10_config(struct m2sdr_dev *dev, struct m2sdr_ptp_clock10_config *cfg)
{
#if defined(CSR_PTP_CLK10_DISCIPLINE_CONTROL_ADDR)
    bool present = false;
    uint32_t control = 0;
    int ret = 0;

    if (!dev || !cfg)
        return M2SDR_ERR_INVAL;

    memset(cfg, 0, sizeof(*cfg));

    ret = m2sdr_has_ptp_clock10(dev, &present);
    if (ret != M2SDR_ERR_OK)
        return ret;
    if (!present)
        return M2SDR_ERR_UNSUPPORTED;

    ret = m2sdr_get_ptp_clock10_control(dev, &control);
    if (ret != M2SDR_ERR_OK)
        return ret;

#ifdef CSR_PTP_CLK10_DISCIPLINE_CONTROL_ENABLE_OFFSET
    cfg->enable = ((control >> CSR_PTP_CLK10_DISCIPLINE_CONTROL_ENABLE_OFFSET) &
        ((1u << CSR_PTP_CLK10_DISCIPLINE_CONTROL_ENABLE_SIZE) - 1u)) != 0;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_CONTROL_HOLDOVER_OFFSET
    cfg->holdover = ((control >> CSR_PTP_CLK10_DISCIPLINE_CONTROL_HOLDOVER_OFFSET) &
        ((1u << CSR_PTP_CLK10_DISCIPLINE_CONTROL_HOLDOVER_SIZE) - 1u)) != 0;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_CONTROL_INVERT_OFFSET
    cfg->invert = ((control >> CSR_PTP_CLK10_DISCIPLINE_CONTROL_INVERT_OFFSET) &
        ((1u << CSR_PTP_CLK10_DISCIPLINE_CONTROL_INVERT_SIZE) - 1u)) != 0;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_UPDATE_CYCLES_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_CLK10_DISCIPLINE_UPDATE_CYCLES_ADDR, &cfg->update_cycles) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_P_GAIN_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_CLK10_DISCIPLINE_P_GAIN_ADDR, &cfg->p_gain) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_I_GAIN_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_CLK10_DISCIPLINE_I_GAIN_ADDR, &cfg->i_gain) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_RATE_LIMIT_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_CLK10_DISCIPLINE_RATE_LIMIT_ADDR, &cfg->rate_limit) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_LOCK_WINDOW_TICKS_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_CLK10_DISCIPLINE_LOCK_WINDOW_TICKS_ADDR, &cfg->lock_window_ticks) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_HALF_PERIOD_TICKS_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_CLK10_DISCIPLINE_HALF_PERIOD_TICKS_ADDR, &cfg->half_period_ticks) != 0)
        return M2SDR_ERR_IO;
#endif

    return M2SDR_ERR_OK;
#else
    (void)dev;
    (void)cfg;
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

int m2sdr_set_ptp_clock10_config(struct m2sdr_dev *dev, const struct m2sdr_ptp_clock10_config *cfg)
{
#if defined(CSR_PTP_CLK10_DISCIPLINE_CONTROL_ADDR)
    bool present = false;
    int ret = 0;

    if (!dev || !cfg)
        return M2SDR_ERR_INVAL;

    ret = m2sdr_has_ptp_clock10(dev, &present);
    if (ret != M2SDR_ERR_OK)
        return ret;
    if (!present)
        return M2SDR_ERR_UNSUPPORTED;

    if (cfg->rate_limit > 0x7fffffffu)
        return M2SDR_ERR_RANGE;

    /*
     * Program loop coefficients before changing the control register. When
     * enable becomes true, hardware can then take MMCM ownership with a fully
     * coherent PI configuration.
     */
#ifdef CSR_PTP_CLK10_DISCIPLINE_UPDATE_CYCLES_ADDR
    if (m2sdr_reg_write(dev, CSR_PTP_CLK10_DISCIPLINE_UPDATE_CYCLES_ADDR, cfg->update_cycles) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_P_GAIN_ADDR
    if (m2sdr_reg_write(dev, CSR_PTP_CLK10_DISCIPLINE_P_GAIN_ADDR, cfg->p_gain) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_I_GAIN_ADDR
    if (m2sdr_reg_write(dev, CSR_PTP_CLK10_DISCIPLINE_I_GAIN_ADDR, cfg->i_gain) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_RATE_LIMIT_ADDR
    if (m2sdr_reg_write(dev, CSR_PTP_CLK10_DISCIPLINE_RATE_LIMIT_ADDR, cfg->rate_limit) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_LOCK_WINDOW_TICKS_ADDR
    if (m2sdr_reg_write(dev, CSR_PTP_CLK10_DISCIPLINE_LOCK_WINDOW_TICKS_ADDR, cfg->lock_window_ticks) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_HALF_PERIOD_TICKS_ADDR
    if (m2sdr_reg_write(dev, CSR_PTP_CLK10_DISCIPLINE_HALF_PERIOD_TICKS_ADDR, cfg->half_period_ticks) != 0)
        return M2SDR_ERR_IO;
#endif

    return m2sdr_write_ptp_clock10_control(
        dev,
        cfg->enable,
        cfg->holdover,
        cfg->invert,
        false,
        false);
#else
    (void)dev;
    (void)cfg;
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

int m2sdr_get_ptp_clock10_status(struct m2sdr_dev *dev, struct m2sdr_ptp_clock10_status *status)
{
#if defined(CSR_PTP_CLK10_DISCIPLINE_STATUS_ADDR)
    bool present = false;
    uint32_t reg = 0;
    uint64_t u64 = 0;
    int ret = 0;

    if (!dev || !status)
        return M2SDR_ERR_INVAL;

    memset(status, 0, sizeof(*status));

    ret = m2sdr_has_ptp_clock10(dev, &present);
    if (ret != M2SDR_ERR_OK)
        return ret;
    if (!present)
        return M2SDR_ERR_UNSUPPORTED;

    if (m2sdr_reg_read(dev, CSR_PTP_CLK10_DISCIPLINE_STATUS_ADDR, &reg) != 0)
        return M2SDR_ERR_IO;
#ifdef CSR_PTP_CLK10_DISCIPLINE_STATUS_ENABLE_OFFSET
    status->enabled = ((reg >> CSR_PTP_CLK10_DISCIPLINE_STATUS_ENABLE_OFFSET) &
        ((1u << CSR_PTP_CLK10_DISCIPLINE_STATUS_ENABLE_SIZE) - 1u)) != 0;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_STATUS_ACTIVE_OFFSET
    status->active = ((reg >> CSR_PTP_CLK10_DISCIPLINE_STATUS_ACTIVE_OFFSET) &
        ((1u << CSR_PTP_CLK10_DISCIPLINE_STATUS_ACTIVE_SIZE) - 1u)) != 0;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_STATUS_REFERENCE_LOCKED_OFFSET
    status->reference_locked = ((reg >> CSR_PTP_CLK10_DISCIPLINE_STATUS_REFERENCE_LOCKED_OFFSET) &
        ((1u << CSR_PTP_CLK10_DISCIPLINE_STATUS_REFERENCE_LOCKED_SIZE) - 1u)) != 0;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_STATUS_CLOCK_LOCKED_OFFSET
    status->clock_locked = ((reg >> CSR_PTP_CLK10_DISCIPLINE_STATUS_CLOCK_LOCKED_OFFSET) &
        ((1u << CSR_PTP_CLK10_DISCIPLINE_STATUS_CLOCK_LOCKED_SIZE) - 1u)) != 0;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_STATUS_HOLDOVER_OFFSET
    status->holdover = ((reg >> CSR_PTP_CLK10_DISCIPLINE_STATUS_HOLDOVER_OFFSET) &
        ((1u << CSR_PTP_CLK10_DISCIPLINE_STATUS_HOLDOVER_SIZE) - 1u)) != 0;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_STATUS_ALIGNED_OFFSET
    status->aligned = ((reg >> CSR_PTP_CLK10_DISCIPLINE_STATUS_ALIGNED_OFFSET) &
        ((1u << CSR_PTP_CLK10_DISCIPLINE_STATUS_ALIGNED_SIZE) - 1u)) != 0;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_STATUS_WAITING_AFTER_REF_OFFSET
    status->waiting_after_ref = ((reg >> CSR_PTP_CLK10_DISCIPLINE_STATUS_WAITING_AFTER_REF_OFFSET) &
        ((1u << CSR_PTP_CLK10_DISCIPLINE_STATUS_WAITING_AFTER_REF_SIZE) - 1u)) != 0;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_STATUS_RATE_LIMITED_OFFSET
    status->rate_limited = ((reg >> CSR_PTP_CLK10_DISCIPLINE_STATUS_RATE_LIMITED_OFFSET) &
        ((1u << CSR_PTP_CLK10_DISCIPLINE_STATUS_RATE_LIMITED_SIZE) - 1u)) != 0;
#endif

#ifdef CSR_PTP_CLK10_DISCIPLINE_PHASE_TICK_PS_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_CLK10_DISCIPLINE_PHASE_TICK_PS_ADDR, &status->phase_tick_ps) != 0)
        return M2SDR_ERR_IO;
#endif
    /*
     * Signed hardware values are exposed through unsigned CSR storage. Cast
     * after reconstructing the raw register words to recover the two's
     * complement phase error and Q0.32 rate command.
     */
#ifdef CSR_PTP_CLK10_DISCIPLINE_LAST_ERROR_TICKS_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_CLK10_DISCIPLINE_LAST_ERROR_TICKS_ADDR, &reg) != 0)
        return M2SDR_ERR_IO;
    status->last_error_ticks = (int32_t)reg;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_LAST_ERROR_NS_ADDR
    if (m2sdr_read_reg_u64(dev, CSR_PTP_CLK10_DISCIPLINE_LAST_ERROR_NS_ADDR, &u64) != 0)
        return M2SDR_ERR_IO;
    status->last_error_ns = (int64_t)u64;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_LAST_RATE_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_CLK10_DISCIPLINE_LAST_RATE_ADDR, &reg) != 0)
        return M2SDR_ERR_IO;
    status->last_rate = (int32_t)reg;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_SAMPLE_COUNT_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_CLK10_DISCIPLINE_SAMPLE_COUNT_ADDR, &status->sample_count) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_REFERENCE_COUNT_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_CLK10_DISCIPLINE_REFERENCE_COUNT_ADDR, &status->reference_count) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_CLK10_COUNT_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_CLK10_DISCIPLINE_CLK10_COUNT_ADDR, &status->clk10_count) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_MISSING_COUNT_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_CLK10_DISCIPLINE_MISSING_COUNT_ADDR, &status->missing_count) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_ALIGN_COUNT_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_CLK10_DISCIPLINE_ALIGN_COUNT_ADDR, &status->align_count) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_LOCK_LOSS_COUNT_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_CLK10_DISCIPLINE_LOCK_LOSS_COUNT_ADDR, &status->lock_loss_count) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_RATE_UPDATE_COUNT_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_CLK10_DISCIPLINE_RATE_UPDATE_COUNT_ADDR, &status->rate_update_count) != 0)
        return M2SDR_ERR_IO;
#endif
#ifdef CSR_PTP_CLK10_DISCIPLINE_SATURATION_COUNT_ADDR
    if (m2sdr_reg_read(dev, CSR_PTP_CLK10_DISCIPLINE_SATURATION_COUNT_ADDR, &status->saturation_count) != 0)
        return M2SDR_ERR_IO;
#endif

    return M2SDR_ERR_OK;
#else
    (void)dev;
    (void)status;
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

int m2sdr_clear_ptp_clock10_counters(struct m2sdr_dev *dev)
{
#if defined(CSR_PTP_CLK10_DISCIPLINE_CONTROL_ADDR)
    struct m2sdr_ptp_clock10_config cfg;
    int ret = 0;

    ret = m2sdr_get_ptp_clock10_config(dev, &cfg);
    if (ret != M2SDR_ERR_OK)
        return ret;

    /* Preserve persistent policy bits and assert only the clear pulse. */
    return m2sdr_write_ptp_clock10_control(
        dev,
        cfg.enable,
        cfg.holdover,
        cfg.invert,
        false,
        true);
#else
    (void)dev;
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

int m2sdr_align_ptp_clock10(struct m2sdr_dev *dev)
{
#if defined(CSR_PTP_CLK10_DISCIPLINE_CONTROL_ADDR)
    struct m2sdr_ptp_clock10_config cfg;
    int ret = 0;

    ret = m2sdr_get_ptp_clock10_config(dev, &cfg);
    if (ret != M2SDR_ERR_OK)
        return ret;

    /* Preserve persistent policy bits and assert only the align pulse. */
    return m2sdr_write_ptp_clock10_control(
        dev,
        cfg.enable,
        cfg.holdover,
        cfg.invert,
        true,
        false);
#else
    (void)dev;
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

/* Latch and read the current hardware time in nanoseconds. */
int m2sdr_get_time(struct m2sdr_dev *dev, uint64_t *time_ns)
{
    uint32_t ctrl = 0;

    if (!dev || !time_ns)
        return M2SDR_ERR_INVAL;

    if (m2sdr_reg_read(dev, CSR_TIME_GEN_CONTROL_ADDR, &ctrl) != 0)
        return M2SDR_ERR_IO;

    /* The time generator snapshots into the read registers on a READ pulse. */
    if (m2sdr_reg_write(dev, CSR_TIME_GEN_CONTROL_ADDR,
        ctrl | (1u << CSR_TIME_GEN_CONTROL_READ_OFFSET)) != 0)
        return M2SDR_ERR_IO;
    if (m2sdr_reg_write(dev, CSR_TIME_GEN_CONTROL_ADDR,
        ctrl & ~(1u << CSR_TIME_GEN_CONTROL_READ_OFFSET)) != 0)
        return M2SDR_ERR_IO;

    return m2sdr_read_reg_u64(dev, CSR_TIME_GEN_READ_TIME_ADDR, time_ns);
}

/* Program the hardware time generator with an absolute time value. */
int m2sdr_set_time(struct m2sdr_dev *dev, uint64_t time_ns)
{
    bool ptp_owned = false;
    int ret = 0;

    if (!dev)
        return M2SDR_ERR_INVAL;

    ret = m2sdr_time_owned_by_ptp(dev, &ptp_owned);
    if (ret != M2SDR_ERR_OK)
        return ret;
    if (ptp_owned)
        return M2SDR_ERR_STATE;

    uint32_t ctrl = 0;
    if (m2sdr_reg_read(dev, CSR_TIME_GEN_CONTROL_ADDR, &ctrl) != 0)
        return M2SDR_ERR_IO;
    /* The control register also holds the time generator's enable and PPS sync_enable: writing
     * only the WRITE pulse (and then 0) cleared enable, and a disabled generator holds the time at
     * its init value, so the board clock stopped at 0 after every set. Keep sync_enable as it was
     * and leave the generator running, as the kernel driver's write path does. */
    ctrl &= ~((1u << CSR_TIME_GEN_CONTROL_READ_OFFSET) | (1u << CSR_TIME_GEN_CONTROL_WRITE_OFFSET));
    ctrl |= (1u << CSR_TIME_GEN_CONTROL_ENABLE_OFFSET);
    if (m2sdr_reg_write(dev, CSR_TIME_GEN_WRITE_TIME_ADDR + 0, (uint32_t)(time_ns >> 32)) != 0)
        return M2SDR_ERR_IO;
    if (m2sdr_reg_write(dev, CSR_TIME_GEN_WRITE_TIME_ADDR + 4, (uint32_t)(time_ns & 0xffffffffu)) != 0)
        return M2SDR_ERR_IO;
    if (m2sdr_reg_write(dev, CSR_TIME_GEN_CONTROL_ADDR, ctrl | (1u << CSR_TIME_GEN_CONTROL_WRITE_OFFSET)) != 0)
        return M2SDR_ERR_IO;
    if (m2sdr_reg_write(dev, CSR_TIME_GEN_CONTROL_ADDR, ctrl) != 0)
        return M2SDR_ERR_IO;
    return M2SDR_ERR_OK;
}

/* GPS time input ---------------------------------------------------------------------------------*/

static int m2sdr_gps_supported(struct m2sdr_dev *dev)
{
#if defined(CSR_GPS_BASE) && defined(CSR_CAPABILITY_FEATURES_GPS_OFFSET)
    uint32_t features = 0;
    if (m2sdr_reg_read(dev, CSR_CAPABILITY_FEATURES_ADDR, &features) != 0)
        return M2SDR_ERR_IO;
    return (features >> CSR_CAPABILITY_FEATURES_GPS_OFFSET) & 1u ? 1 : 0;
#else
    (void)dev;
    return 0;
#endif
}

#define M2SDR_GPS_REQUIRE(dev)                         \
    do {                                               \
        int _s;                                        \
        if (!(dev))                                    \
            return M2SDR_ERR_INVAL;                    \
        _s = m2sdr_gps_supported(dev);                 \
        if (_s < 0)                                    \
            return _s;                                 \
        if (!_s)                                       \
            return M2SDR_ERR_UNSUPPORTED;              \
    } while (0)

#if defined(CSR_GPS_BASE)
#define M2SDR_GPS_BIT(word, reg, field) \
    (((word) >> CSR_GPS_##reg##_##field##_OFFSET) & 1u)
#endif

int m2sdr_gps_get_status(struct m2sdr_dev *dev, struct m2sdr_gps_status *status)
{
    M2SDR_GPS_REQUIRE(dev);
    if (!status)
        return M2SDR_ERR_INVAL;
#if defined(CSR_GPS_BASE)
    uint32_t st = 0, ctl = 0, tctl = 0, tw = 0, sysclk = 0, v = 0;
    uint64_t v64 = 0;

    memset(status, 0, sizeof(*status));
    if (m2sdr_reg_read(dev, CSR_GPS_STATUS_ADDR, &st) != 0 ||
        m2sdr_reg_read(dev, CSR_GPS_CONTROL_ADDR, &ctl) != 0 ||
        m2sdr_reg_read(dev, CSR_TIME_GEN_CONTROL_ADDR, &tctl) != 0 ||
        m2sdr_reg_read(dev, CSR_GPS_TUNING_WORD_ADDR, &tw) != 0 ||
        m2sdr_reg_read(dev, CSR_GPS_SYS_CLK_FREQ_ADDR, &sysclk) != 0)
        return M2SDR_ERR_IO;
    status->utc_valid  = M2SDR_GPS_BIT(st, STATUS, UTC_VALID);
    status->utc_fresh  = M2SDR_GPS_BIT(st, STATUS, UTC_FRESH);
    status->pps_alive  = M2SDR_GPS_BIT(st, STATUS, PPS_ALIVE);
    status->pending    = M2SDR_GPS_BIT(st, STATUS, PENDING);
    status->synced     = M2SDR_GPS_BIT(st, STATUS, SYNCED);
    status->once_armed = M2SDR_GPS_BIT(st, STATUS, ONCE_ARMED);
    status->sync_every = M2SDR_GPS_BIT(ctl, CONTROL, SYNC_EVERY);
    status->pps_bypass = M2SDR_GPS_BIT(ctl, CONTROL, PPS_BYPASS);
    status->time_sync_enable = (tctl >> CSR_TIME_GEN_CONTROL_SYNC_ENABLE_OFFSET) & 1u;
    status->baudrate   = (uint32_t)(((uint64_t)tw * sysclk + (1ull << 31)) >> 32);

    if (m2sdr_read_reg_u64(dev, CSR_GPS_EPOCH_ADDR, &v64) != 0) return M2SDR_ERR_IO;
    status->epoch = v64;
    if (m2sdr_read_reg_u64(dev, CSR_GPS_PPS_TIME_ADDR, &v64) != 0) return M2SDR_ERR_IO;
    status->pps_time_ns = v64;
    if (m2sdr_read_reg_u64(dev, CSR_GPS_SYNC_EPOCH_ADDR, &v64) != 0) return M2SDR_ERR_IO;
    status->sync_epoch = v64;

#define M2SDR_GPS_READ32(addr, dst)                         \
    do {                                                    \
        if (m2sdr_reg_read(dev, (addr), &v) != 0)           \
            return M2SDR_ERR_IO;                            \
        (dst) = v;                                          \
    } while (0)
    M2SDR_GPS_READ32(CSR_GPS_T_ACC_ADDR,        status->t_acc_ns);
    M2SDR_GPS_READ32(CSR_GPS_NANO_ADDR,         v); status->nano_ns = (int32_t)v;
    M2SDR_GPS_READ32(CSR_GPS_SYNC_OFFSET_ADDR,  status->sync_offset_ns);
    M2SDR_GPS_READ32(CSR_GPS_MSG_COUNT_ADDR,    status->msg_count);
    M2SDR_GPS_READ32(CSR_GPS_CK_ERRORS_ADDR,    status->ck_errors);
    M2SDR_GPS_READ32(CSR_GPS_PPS_COUNT_ADDR,    status->pps_count);
    M2SDR_GPS_READ32(CSR_GPS_PPS_REJECTED_ADDR, status->pps_rejected);
    M2SDR_GPS_READ32(CSR_GPS_SYNC_COUNT_ADDR,   status->sync_count);
    M2SDR_GPS_READ32(CSR_GPS_PPS_NO_UTC_ADDR,   status->pps_no_utc);
#undef M2SDR_GPS_READ32
    return M2SDR_ERR_OK;
#else
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

int m2sdr_gps_set_sync(struct m2sdr_dev *dev, enum m2sdr_gps_sync_mode mode)
{
    M2SDR_GPS_REQUIRE(dev);
#if defined(CSR_GPS_BASE)
    uint32_t ctl = 0, tctl = 0;
    bool ptp_owned = false;
    int ret;

    if (mode != M2SDR_GPS_SYNC_OFF && mode != M2SDR_GPS_SYNC_EVERY_PPS && mode != M2SDR_GPS_SYNC_ONCE)
        return M2SDR_ERR_INVAL;
    if (mode != M2SDR_GPS_SYNC_OFF) {
        ret = m2sdr_time_owned_by_ptp(dev, &ptp_owned);
        if (ret != M2SDR_ERR_OK)
            return ret;
        if (ptp_owned)
            return M2SDR_ERR_STATE;
    }
    if (m2sdr_reg_read(dev, CSR_GPS_CONTROL_ADDR, &ctl) != 0 ||
        m2sdr_reg_read(dev, CSR_TIME_GEN_CONTROL_ADDR, &tctl) != 0)
        return M2SDR_ERR_IO;

    /* Time generator: keep enable, never re-issue its read/write pulses, set sync_enable. */
    tctl &= ~((1u << CSR_TIME_GEN_CONTROL_READ_OFFSET) | (1u << CSR_TIME_GEN_CONTROL_WRITE_OFFSET));
    if (mode == M2SDR_GPS_SYNC_OFF)
        tctl &= ~(1u << CSR_TIME_GEN_CONTROL_SYNC_ENABLE_OFFSET);
    else
        tctl |= (1u << CSR_TIME_GEN_CONTROL_SYNC_ENABLE_OFFSET);
    if (m2sdr_reg_write(dev, CSR_TIME_GEN_CONTROL_ADDR, tctl) != 0)
        return M2SDR_ERR_IO;

    ctl &= ~((1u << CSR_GPS_CONTROL_SYNC_EVERY_OFFSET) | (1u << CSR_GPS_CONTROL_SYNC_ONCE_OFFSET) |
             (1u << CSR_GPS_CONTROL_CLEAR_OFFSET));
    ctl |= (1u << CSR_GPS_CONTROL_ENABLE_OFFSET);
    if (mode == M2SDR_GPS_SYNC_EVERY_PPS)
        ctl |= (1u << CSR_GPS_CONTROL_SYNC_EVERY_OFFSET);
    if (mode == M2SDR_GPS_SYNC_ONCE)
        ctl |= (1u << CSR_GPS_CONTROL_SYNC_ONCE_OFFSET); /* Pulse field: arms one sync. */
    if (m2sdr_reg_write(dev, CSR_GPS_CONTROL_ADDR, ctl) != 0)
        return M2SDR_ERR_IO;
    return M2SDR_ERR_OK;
#else
    (void)mode;
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

int m2sdr_gps_set_baudrate(struct m2sdr_dev *dev, uint32_t baudrate)
{
    M2SDR_GPS_REQUIRE(dev);
#if defined(CSR_GPS_BASE)
    uint32_t sysclk = 0;
    if (baudrate == 0)
        return M2SDR_ERR_RANGE;
    if (m2sdr_reg_read(dev, CSR_GPS_SYS_CLK_FREQ_ADDR, &sysclk) != 0)
        return M2SDR_ERR_IO;
    /* The UART samples at the sys clock: keep at least 8 samples per bit. */
    if (sysclk == 0 || (uint64_t)baudrate * 8u > sysclk)
        return M2SDR_ERR_RANGE;
    uint32_t tw = (uint32_t)((((uint64_t)baudrate << 32) + sysclk / 2) / sysclk);
    if (m2sdr_reg_write(dev, CSR_GPS_TUNING_WORD_ADDR, tw) != 0)
        return M2SDR_ERR_IO;
    return M2SDR_ERR_OK;
#else
    (void)baudrate;
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

int m2sdr_gps_set_sync_offset(struct m2sdr_dev *dev, uint32_t offset_ns)
{
    M2SDR_GPS_REQUIRE(dev);
#if defined(CSR_GPS_BASE)
    if (m2sdr_reg_write(dev, CSR_GPS_SYNC_OFFSET_ADDR, offset_ns) != 0)
        return M2SDR_ERR_IO;
    return M2SDR_ERR_OK;
#else
    (void)offset_ns;
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

int m2sdr_gps_clear_counters(struct m2sdr_dev *dev)
{
    M2SDR_GPS_REQUIRE(dev);
#if defined(CSR_GPS_BASE)
    uint32_t ctl = 0;
    if (m2sdr_reg_read(dev, CSR_GPS_CONTROL_ADDR, &ctl) != 0)
        return M2SDR_ERR_IO;
    ctl &= ~(1u << CSR_GPS_CONTROL_SYNC_ONCE_OFFSET);
    if (m2sdr_reg_write(dev, CSR_GPS_CONTROL_ADDR, ctl | (1u << CSR_GPS_CONTROL_CLEAR_OFFSET)) != 0)
        return M2SDR_ERR_IO;
    return M2SDR_ERR_OK;
#else
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

int m2sdr_gps_set_pps_bypass(struct m2sdr_dev *dev, bool bypass)
{
    M2SDR_GPS_REQUIRE(dev);
#if defined(CSR_GPS_BASE)
    uint32_t ctl = 0;
    if (m2sdr_reg_read(dev, CSR_GPS_CONTROL_ADDR, &ctl) != 0)
        return M2SDR_ERR_IO;
    /* Never re-issue the pulse fields. */
    ctl &= ~((1u << CSR_GPS_CONTROL_SYNC_ONCE_OFFSET) | (1u << CSR_GPS_CONTROL_CLEAR_OFFSET) |
             (1u << CSR_GPS_CONTROL_PPS_BYPASS_OFFSET));
    if (bypass)
        ctl |= (1u << CSR_GPS_CONTROL_PPS_BYPASS_OFFSET);
    if (m2sdr_reg_write(dev, CSR_GPS_CONTROL_ADDR, ctl) != 0)
        return M2SDR_ERR_IO;
    return M2SDR_ERR_OK;
#else
    (void)bypass;
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

/* M.2 breakout GPIO --------------------------------------------------------------------------------*/

static int m2sdr_feature_bit(struct m2sdr_dev *dev, int offset)
{
    uint32_t features = 0;
    if (offset < 0)
        return 0;
    if (m2sdr_reg_read(dev, CSR_CAPABILITY_FEATURES_ADDR, &features) != 0)
        return M2SDR_ERR_IO;
    return (features >> offset) & 1u ? 1 : 0;
}

#define M2SDR_FEATURE_REQUIRE(dev, offset)             \
    do {                                               \
        int _s;                                        \
        if (!(dev))                                    \
            return M2SDR_ERR_INVAL;                    \
        _s = m2sdr_feature_bit(dev, offset);           \
        if (_s < 0)                                    \
            return _s;                                 \
        if (!_s)                                       \
            return M2SDR_ERR_UNSUPPORTED;              \
    } while (0)

#if defined(CSR_M2_GPIO_BASE) && defined(CSR_CAPABILITY_FEATURES_M2_GPIO_OFFSET)
#define M2SDR_M2_GPIO_FEATURE CSR_CAPABILITY_FEATURES_M2_GPIO_OFFSET
#else
#define M2SDR_M2_GPIO_FEATURE (-1)
#endif

static const char *const m2sdr_m2_gpio_names[M2SDR_M2_GPIO_COUNT] = {
    "pps_in", "pps_out", "gpio1", "gpio2", "gpio3", "gpio4", "gpio5",
};

const char *m2sdr_m2_gpio_name(unsigned pin)
{
    return pin < M2SDR_M2_GPIO_COUNT ? m2sdr_m2_gpio_names[pin] : NULL;
}

int m2sdr_m2_gpio_get(struct m2sdr_dev *dev, struct m2sdr_m2_gpio_state *state)
{
    M2SDR_FEATURE_REQUIRE(dev, M2SDR_M2_GPIO_FEATURE);
    if (!state)
        return M2SDR_ERR_INVAL;
#if defined(CSR_M2_GPIO_BASE)
    memset(state, 0, sizeof(*state));
    if (m2sdr_reg_read(dev, CSR_M2_GPIO_OE_ADDR,        &state->oe)        != 0 ||
        m2sdr_reg_read(dev, CSR_M2_GPIO_OUT_ADDR,       &state->out)       != 0 ||
        m2sdr_reg_read(dev, CSR_M2_GPIO_FUNC_ADDR,      &state->func)      != 0 ||
        m2sdr_reg_read(dev, CSR_M2_GPIO_IN_ADDR,        &state->in)        != 0 ||
        m2sdr_reg_read(dev, CSR_M2_GPIO_FUNC_MASK_ADDR, &state->func_mask) != 0)
        return M2SDR_ERR_IO;
    return M2SDR_ERR_OK;
#else
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

enum m2sdr_m2_gpio_mode m2sdr_m2_gpio_mode_of(const struct m2sdr_m2_gpio_state *state, unsigned pin)
{
    uint32_t bit = 1u << pin;
    if (!state || pin >= M2SDR_M2_GPIO_COUNT)
        return M2SDR_M2_GPIO_INPUT;
    if (state->func & state->func_mask & bit)
        return M2SDR_M2_GPIO_FUNCTION;
    if (state->oe & bit)
        return (state->out & bit) ? M2SDR_M2_GPIO_HIGH : M2SDR_M2_GPIO_LOW;
    return M2SDR_M2_GPIO_INPUT;
}

int m2sdr_m2_gpio_set(struct m2sdr_dev *dev, enum m2sdr_m2_gpio_pin pin, enum m2sdr_m2_gpio_mode mode)
{
    M2SDR_FEATURE_REQUIRE(dev, M2SDR_M2_GPIO_FEATURE);
    if ((unsigned)pin >= M2SDR_M2_GPIO_COUNT)
        return M2SDR_ERR_INVAL;
#if defined(CSR_M2_GPIO_BASE)
    struct m2sdr_m2_gpio_state st;
    int rc = m2sdr_m2_gpio_get(dev, &st);
    uint32_t bit = 1u << pin;
    if (rc != M2SDR_ERR_OK)
        return rc;
    switch (mode) {
    case M2SDR_M2_GPIO_INPUT:
        st.func &= ~bit; st.oe &= ~bit;
        break;
    case M2SDR_M2_GPIO_LOW:
        st.func &= ~bit; st.out &= ~bit; st.oe |= bit;
        break;
    case M2SDR_M2_GPIO_HIGH:
        st.func &= ~bit; st.out |= bit; st.oe |= bit;
        break;
    case M2SDR_M2_GPIO_FUNCTION:
        if (!(st.func_mask & bit))
            return M2SDR_ERR_INVAL; /* No output function on this pin. */
        st.func |= bit;
        break;
    default:
        return M2SDR_ERR_INVAL;
    }
    /* Level before enable, so a pin turned into an output starts at the requested level. */
    if (m2sdr_reg_write(dev, CSR_M2_GPIO_OUT_ADDR,  st.out)  != 0 ||
        m2sdr_reg_write(dev, CSR_M2_GPIO_FUNC_ADDR, st.func) != 0 ||
        m2sdr_reg_write(dev, CSR_M2_GPIO_OE_ADDR,   st.oe)   != 0)
        return M2SDR_ERR_IO;
    return M2SDR_ERR_OK;
#else
    (void)mode;
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

/* VITA 49.2 RX framing -----------------------------------------------------------------------------*/

#if defined(CSR_VRT_RX_BASE) && defined(CSR_CAPABILITY_FEATURES_RX_VRT_OFFSET)
#define M2SDR_RX_VRT_FEATURE CSR_CAPABILITY_FEATURES_RX_VRT_OFFSET
#else
#define M2SDR_RX_VRT_FEATURE (-1)
#endif

int m2sdr_set_rx_vrt(struct m2sdr_dev *dev, bool enable, uint32_t stream_id, uint32_t class_codes)
{
    M2SDR_FEATURE_REQUIRE(dev, M2SDR_RX_VRT_FEATURE);
#if defined(CSR_VRT_RX_BASE)
    /* One packet per 8192-byte DMA buffer: 1024 64-bit words, of which the VRT prologue and
     * trailer take 4 (the legacy header 2). */
    uint32_t frame_cycles = 8192 / 8 - (enable ? 4 : 2);
    if (class_codes == 0) {
        class_codes = M2SDR_VRT_CLASS_SC16;
#ifdef CSR_AD9361_PHY_CONTROL_ADDR
        /* PHY mode 0 is 2R2T: the payload alternates RX1/RX2 words. */
        uint32_t phy = 0;
        if (m2sdr_reg_read(dev, CSR_AD9361_PHY_CONTROL_ADDR, &phy) == 0 &&
            !(phy & (1u << CSR_AD9361_PHY_CONTROL_MODE_OFFSET)))
            class_codes |= M2SDR_VRT_CLASS_2CH;
#endif
    }
    if (m2sdr_reg_write(dev, CSR_VRT_RX_CONTROL_ADDR, 0) != 0 ||
        m2sdr_reg_write(dev, CSR_VRT_RX_STREAM_ID_ADDR, stream_id) != 0 ||
        m2sdr_reg_write(dev, CSR_VRT_RX_CLASS_CODES_ADDR, class_codes) != 0 ||
        m2sdr_reg_write(dev, CSR_HEADER_RX_FRAME_CYCLES_ADDR, frame_cycles) != 0)
        return M2SDR_ERR_IO;
    if (enable &&
        m2sdr_reg_write(dev, CSR_VRT_RX_CONTROL_ADDR, 1u << CSR_VRT_RX_CONTROL_ENABLE_OFFSET) != 0)
        return M2SDR_ERR_IO;
    return M2SDR_ERR_OK;
#else
    (void)enable; (void)stream_id; (void)class_codes;
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

int m2sdr_set_rx_vrt_offset(struct m2sdr_dev *dev, uint32_t offset_cycles)
{
    M2SDR_FEATURE_REQUIRE(dev, M2SDR_RX_VRT_FEATURE);
#if defined(CSR_VRT_RX_BASE)
    if (m2sdr_reg_write(dev, CSR_VRT_RX_TIME_OFFSET_ADDR, offset_cycles) != 0)
        return M2SDR_ERR_IO;
    return M2SDR_ERR_OK;
#else
    (void)offset_cycles;
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

int m2sdr_get_rx_vrt_status(struct m2sdr_dev *dev, struct m2sdr_vrt_rx_status *status)
{
    M2SDR_FEATURE_REQUIRE(dev, M2SDR_RX_VRT_FEATURE);
    if (!status)
        return M2SDR_ERR_INVAL;
#if defined(CSR_VRT_RX_BASE)
    uint32_t ctl = 0, st = 0;
    memset(status, 0, sizeof(*status));
    if (m2sdr_reg_read(dev, CSR_VRT_RX_CONTROL_ADDR,          &ctl)                   != 0 ||
        m2sdr_reg_read(dev, CSR_VRT_RX_TIME_STATUS_ADDR,      &st)                    != 0 ||
        m2sdr_reg_read(dev, CSR_VRT_RX_TIME_RATE_ADDR,        &status->rate_cycles)   != 0 ||
        m2sdr_reg_read(dev, CSR_VRT_RX_TIME_SECOND_ADDR,      &status->second)        != 0 ||
        m2sdr_reg_read(dev, CSR_VRT_RX_TIME_PPS_UPDATES_ADDR, &status->pps_updates)   != 0 ||
        m2sdr_reg_read(dev, CSR_VRT_RX_TIME_EPOCH_JUMPS_ADDR, &status->epoch_jumps)   != 0 ||
        m2sdr_reg_read(dev, CSR_VRT_RX_TIME_OFFSET_ADDR,      &status->offset_cycles) != 0 ||
        m2sdr_reg_read(dev, CSR_VRT_RX_STREAM_ID_ADDR,        &status->stream_id)     != 0 ||
        m2sdr_reg_read(dev, CSR_VRT_RX_CLASS_OUI_ADDR,        &status->class_oui)     != 0 ||
        m2sdr_reg_read(dev, CSR_VRT_RX_CLASS_CODES_ADDR,      &status->class_codes)   != 0 ||
        m2sdr_reg_read(dev, CSR_VRT_RX_PACKETS_ADDR,          &status->packets)       != 0 ||
        m2sdr_reg_read(dev, CSR_VRT_RX_SAMPLE_LOSS_ADDR,      &status->sample_loss)   != 0 ||
        m2sdr_reg_read(dev, CSR_VRT_RX_UNCALIBRATED_ADDR,     &status->uncalibrated)  != 0 ||
        m2sdr_reg_read(dev, CSR_VRT_RX_LAST_TSI_ADDR,         &status->last_tsi)      != 0 ||
        m2sdr_read_reg_u64(dev, CSR_VRT_RX_LAST_TSF_ADDR,     &status->last_tsf)      != 0)
        return M2SDR_ERR_IO;
    status->enabled    = (ctl >> CSR_VRT_RX_CONTROL_ENABLE_OFFSET) & 1u;
    status->utc_valid  = (st >> CSR_VRT_RX_TIME_STATUS_UTC_VALID_OFFSET)  & 1u;
    status->pps_record = (st >> CSR_VRT_RX_TIME_STATUS_PPS_RECORD_OFFSET) & 1u;
    status->rate_valid = (st >> CSR_VRT_RX_TIME_STATUS_RATE_VALID_OFFSET) & 1u;
    status->rate_ok    = (st >> CSR_VRT_RX_TIME_STATUS_RATE_OK_OFFSET)    & 1u;
    return M2SDR_ERR_OK;
#else
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

static uint32_t m2sdr_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

int m2sdr_vrt_parse(const void *buf, size_t len, struct m2sdr_vrt_packet *pkt)
{
    const uint8_t *b = (const uint8_t *)buf;
    if (!buf || !pkt || len < 8 * 4)
        return M2SDR_ERR_INVAL;
    memset(pkt, 0, sizeof(*pkt));
    pkt->header       = m2sdr_be32(b);
    pkt->packet_type  = pkt->header >> 28;
    pkt->packet_count = (pkt->header >> 16) & 0xf;
    pkt->size_words   = pkt->header & 0xffff;
    pkt->tsi_type     = (pkt->header >> 22) & 3;
    pkt->tsf_type     = (pkt->header >> 20) & 3;
    /* Signal data with stream ID, class ID and trailer: what the gateware makes. */
    if (pkt->packet_type != 1 || !((pkt->header >> 27) & 1) || !((pkt->header >> 26) & 1))
        return M2SDR_ERR_INVAL;
    if (pkt->size_words < 8 || (size_t)pkt->size_words * 4 > len)
        return M2SDR_ERR_INVAL;
    pkt->stream_id     = m2sdr_be32(b + 4);
    pkt->class_oui     = m2sdr_be32(b + 8) & 0xffffff;
    pkt->class_codes   = m2sdr_be32(b + 12);
    pkt->tsi           = m2sdr_be32(b + 16);
    pkt->tsf           = ((uint64_t)m2sdr_be32(b + 20) << 32) | m2sdr_be32(b + 24);
    pkt->payload       = (const uint32_t *)(b + 28);
    pkt->payload_words = pkt->size_words - 8;
    pkt->trailer       = m2sdr_be32(b + (size_t)(pkt->size_words - 1) * 4);
#define M2SDR_VRT_TRAILER(bit) (((pkt->trailer >> ((bit) + 12)) & 1) && ((pkt->trailer >> (bit)) & 1))
    pkt->calibrated  = M2SDR_VRT_TRAILER(19);
    pkt->valid_data  = M2SDR_VRT_TRAILER(18);
    pkt->ref_lock    = M2SDR_VRT_TRAILER(17);
    pkt->sample_loss = M2SDR_VRT_TRAILER(12);
#undef M2SDR_VRT_TRAILER
    return M2SDR_ERR_OK;
}

void m2sdr_vrt_payload_to_sc16(const uint32_t *payload, unsigned words, int16_t *iq)
{
    const uint8_t *b = (const uint8_t *)payload;
    for (unsigned i = 0; i < words; i++) {
        uint32_t v = m2sdr_be32(b + 4 * (size_t)i);
        iq[2 * i + 0] = (int16_t)(v >> 16);
        iq[2 * i + 1] = (int16_t)(v & 0xffff);
    }
}

/* Read the 64-bit FPGA DNA value used as the stable board serial source. */
int m2sdr_get_fpga_dna(struct m2sdr_dev *dev, uint64_t *dna)
{
    if (!dev || !dna)
        return M2SDR_ERR_INVAL;

#ifdef CSR_DNA_BASE
    return m2sdr_read_reg_u64(dev, CSR_DNA_ID_ADDR, dna);
#else
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

/* Convert raw XADC measurements into engineering units. */
int m2sdr_get_fpga_sensors(struct m2sdr_dev *dev, struct m2sdr_fpga_sensors *sensors)
{
    uint32_t temp = 0;
    uint32_t vccint = 0;
    uint32_t vccaux = 0;
    uint32_t vccbram = 0;

    if (!dev || !sensors)
        return M2SDR_ERR_INVAL;

#ifdef CSR_XADC_BASE
    if (m2sdr_reg_read(dev, CSR_XADC_TEMPERATURE_ADDR, &temp) != 0)
        return M2SDR_ERR_IO;
    if (m2sdr_reg_read(dev, CSR_XADC_VCCINT_ADDR, &vccint) != 0)
        return M2SDR_ERR_IO;
    if (m2sdr_reg_read(dev, CSR_XADC_VCCAUX_ADDR, &vccaux) != 0)
        return M2SDR_ERR_IO;
    if (m2sdr_reg_read(dev, CSR_XADC_VCCBRAM_ADDR, &vccbram) != 0)
        return M2SDR_ERR_IO;

    sensors->temperature_c = (double)temp * 503.975 / 4096.0 - 273.15;
    sensors->vccint_v      = (double)vccint  / 4096.0 * 3.0;
    sensors->vccaux_v      = (double)vccaux  / 4096.0 * 3.0;
    sensors->vccbram_v     = (double)vccbram / 4096.0 * 3.0;
    return M2SDR_ERR_OK;
#else
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

/* Control helpers */
/*-----------------*/

static void m2sdr_reset_keep_error(int rc, int *status)
{
    if (rc != M2SDR_ERR_OK && rc != M2SDR_ERR_UNSUPPORTED && *status == M2SDR_ERR_OK)
        *status = rc;
}

/* Drive the FPGA-connected AD9361 EN_AGC pin without disturbing the other
 * AD9361 config bits in the same CSR. */
int m2sdr_set_agc_pin(struct m2sdr_dev *dev, bool enable)
{
#if defined(CSR_AD9361_CONFIG_ADDR) && defined(CSR_AD9361_CONFIG_EN_AGC_OFFSET)
    uint32_t value;
    int rc;

    if (!dev)
        return M2SDR_ERR_INVAL;

    rc = m2sdr_reg_read(dev, CSR_AD9361_CONFIG_ADDR, &value);
    if (rc != M2SDR_ERR_OK)
        return rc;

    if (enable)
        value |= (1u << CSR_AD9361_CONFIG_EN_AGC_OFFSET);
    else
        value &= ~(1u << CSR_AD9361_CONFIG_EN_AGC_OFFSET);

    return m2sdr_reg_write(dev, CSR_AD9361_CONFIG_ADDR, value);
#else
    (void)dev;
    (void)enable;
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

int m2sdr_get_agc_pin(struct m2sdr_dev *dev, bool *enabled)
{
#if defined(CSR_AD9361_CONFIG_ADDR) && defined(CSR_AD9361_CONFIG_EN_AGC_OFFSET)
    uint32_t value;
    int rc;

    if (!dev || !enabled)
        return M2SDR_ERR_INVAL;

    rc = m2sdr_reg_read(dev, CSR_AD9361_CONFIG_ADDR, &value);
    if (rc != M2SDR_ERR_OK)
        return rc;

    *enabled = (value & (1u << CSR_AD9361_CONFIG_EN_AGC_OFFSET)) != 0;
    return M2SDR_ERR_OK;
#else
    (void)dev;
    (void)enabled;
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

struct m2sdr_agc_counter_regs {
    uint32_t control_addr;
    uint32_t status_addr;
};

static int m2sdr_agc_counter_regs(enum m2sdr_agc_detector detector,
                                  struct m2sdr_agc_counter_regs *regs)
{
    if (!regs)
        return M2SDR_ERR_INVAL;

#if defined(CSR_AD9361_AGC_COUNT_RX1_LOW_CONTROL_ADDR)
    switch (detector) {
    case M2SDR_AGC_DETECTOR_RX1_LOW:
        regs->control_addr = CSR_AD9361_AGC_COUNT_RX1_LOW_CONTROL_ADDR;
        regs->status_addr  = CSR_AD9361_AGC_COUNT_RX1_LOW_STATUS_ADDR;
        return M2SDR_ERR_OK;
    case M2SDR_AGC_DETECTOR_RX1_HIGH:
        regs->control_addr = CSR_AD9361_AGC_COUNT_RX1_HIGH_CONTROL_ADDR;
        regs->status_addr  = CSR_AD9361_AGC_COUNT_RX1_HIGH_STATUS_ADDR;
        return M2SDR_ERR_OK;
    case M2SDR_AGC_DETECTOR_RX2_LOW:
        regs->control_addr = CSR_AD9361_AGC_COUNT_RX2_LOW_CONTROL_ADDR;
        regs->status_addr  = CSR_AD9361_AGC_COUNT_RX2_LOW_STATUS_ADDR;
        return M2SDR_ERR_OK;
    case M2SDR_AGC_DETECTOR_RX2_HIGH:
        regs->control_addr = CSR_AD9361_AGC_COUNT_RX2_HIGH_CONTROL_ADDR;
        regs->status_addr  = CSR_AD9361_AGC_COUNT_RX2_HIGH_STATUS_ADDR;
        return M2SDR_ERR_OK;
    default:
        return M2SDR_ERR_RANGE;
    }
#else
    (void)detector;
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

int m2sdr_configure_agc_counter(struct m2sdr_dev *dev,
                                enum m2sdr_agc_detector detector,
                                const struct m2sdr_agc_counter_config *config)
{
#if defined(CSR_AD9361_AGC_COUNT_RX1_LOW_CONTROL_ADDR)
    struct m2sdr_agc_counter_regs regs;
    uint32_t control = 0;
    int rc;

    if (!dev || !config)
        return M2SDR_ERR_INVAL;

    rc = m2sdr_agc_counter_regs(detector, &regs);
    if (rc != M2SDR_ERR_OK)
        return rc;

    if (config->enable)
        control |= (1u << CSR_AD9361_AGC_COUNT_RX1_LOW_CONTROL_ENABLE_OFFSET);
    if (config->clear)
        control |= (1u << CSR_AD9361_AGC_COUNT_RX1_LOW_CONTROL_CLEAR_OFFSET);
    control |= ((uint32_t)config->threshold <<
        CSR_AD9361_AGC_COUNT_RX1_LOW_CONTROL_THRESHOLD_OFFSET);

    return m2sdr_reg_write(dev, regs.control_addr, control);
#else
    (void)dev;
    (void)detector;
    (void)config;
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

int m2sdr_clear_agc_counter(struct m2sdr_dev *dev, enum m2sdr_agc_detector detector)
{
#if defined(CSR_AD9361_AGC_COUNT_RX1_LOW_CONTROL_ADDR)
    struct m2sdr_agc_counter_regs regs;
    uint32_t control;
    int rc;

    if (!dev)
        return M2SDR_ERR_INVAL;

    rc = m2sdr_agc_counter_regs(detector, &regs);
    if (rc != M2SDR_ERR_OK)
        return rc;

    rc = m2sdr_reg_read(dev, regs.control_addr, &control);
    if (rc != M2SDR_ERR_OK)
        return rc;

    control |= (1u << CSR_AD9361_AGC_COUNT_RX1_LOW_CONTROL_CLEAR_OFFSET);
    return m2sdr_reg_write(dev, regs.control_addr, control);
#else
    (void)dev;
    (void)detector;
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

int m2sdr_get_agc_count(struct m2sdr_dev *dev, enum m2sdr_agc_detector detector,
                        uint32_t *count)
{
#if defined(CSR_AD9361_AGC_COUNT_RX1_LOW_CONTROL_ADDR)
    struct m2sdr_agc_counter_regs regs;
    int rc;

    if (!dev || !count)
        return M2SDR_ERR_INVAL;

    rc = m2sdr_agc_counter_regs(detector, &regs);
    if (rc != M2SDR_ERR_OK)
        return rc;

    return m2sdr_reg_read(dev, regs.status_addr, count);
#else
    (void)dev;
    (void)detector;
    (void)count;
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

/* Select FPGA-side AD9361 sample transport packing. */
int m2sdr_set_sample_format(struct m2sdr_dev *dev, enum m2sdr_format format)
{
    uint32_t mode;

    if (!dev)
        return M2SDR_ERR_INVAL;

    switch (format) {
    case M2SDR_FORMAT_SC16_Q11:
        mode = 0;
        break;
    case M2SDR_FORMAT_SC8_Q7:
        mode = 1;
        break;
    case M2SDR_FORMAT_BFP8_Q11:
        mode = 2;
        break;
    default:
        return M2SDR_ERR_UNSUPPORTED;
    }

#ifdef CSR_AD9361_BITMODE_ADDR
    if (m2sdr_reg_write(dev, CSR_AD9361_BITMODE_ADDR, mode) != 0)
        return M2SDR_ERR_IO;
    return M2SDR_ERR_OK;
#else
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

/* Select 8-bit or 16-bit AD9361 sample packing in the FPGA datapath. */
int m2sdr_set_bitmode(struct m2sdr_dev *dev, bool enable_8bit)
{
    return m2sdr_set_sample_format(dev, enable_8bit ? M2SDR_FORMAT_SC8_Q7 : M2SDR_FORMAT_SC16_Q11);
}

/* Enable or disable the FPGA DMA loopback path when the backend supports it. */
int m2sdr_set_dma_loopback(struct m2sdr_dev *dev, bool enable)
{
    if (!dev)
        return M2SDR_ERR_INVAL;

#ifdef CSR_PCIE_DMA0_LOOPBACK_ENABLE_ADDR
    if (m2sdr_reg_write(dev, CSR_PCIE_DMA0_LOOPBACK_ENABLE_ADDR, enable ? 1 : 0) != 0)
        return M2SDR_ERR_IO;
    return M2SDR_ERR_OK;
#else
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

/* Enable or disable the common TX stream to RX stream loopback path. */
int m2sdr_set_txrx_loopback(struct m2sdr_dev *dev, bool enable)
{
    if (!dev)
        return M2SDR_ERR_INVAL;

#if defined(CSR_TXRX_LOOPBACK_CONTROL_ADDR) && \
    defined(CSR_TXRX_LOOPBACK_CONTROL_ENABLE_OFFSET)
    uint32_t control = (enable ? 1u : 0u) << CSR_TXRX_LOOPBACK_CONTROL_ENABLE_OFFSET;
    if (m2sdr_reg_write(dev, CSR_TXRX_LOOPBACK_CONTROL_ADDR, control) != 0)
        return M2SDR_ERR_IO;
    return M2SDR_ERR_OK;
#else
    (void)enable;
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

/* Enable or disable the RFIC PHY TX data to RX data loopback path. */
int m2sdr_set_rfic_data_loopback(struct m2sdr_dev *dev, bool enable)
{
    uint32_t control = 0;
    uint32_t mask;

    if (!dev)
        return M2SDR_ERR_INVAL;

#if defined(CSR_AD9361_PHY_CONTROL_ADDR) && \
    defined(CSR_AD9361_PHY_CONTROL_LOOPBACK_OFFSET) && \
    defined(CSR_AD9361_PHY_CONTROL_LOOPBACK_SIZE)
    mask = ((1u << CSR_AD9361_PHY_CONTROL_LOOPBACK_SIZE) - 1u) <<
        CSR_AD9361_PHY_CONTROL_LOOPBACK_OFFSET;
    if (m2sdr_reg_read(dev, CSR_AD9361_PHY_CONTROL_ADDR, &control) != 0)
        return M2SDR_ERR_IO;
    control &= ~mask;
    if (enable)
        control |= 1u << CSR_AD9361_PHY_CONTROL_LOOPBACK_OFFSET;
    if (m2sdr_reg_write(dev, CSR_AD9361_PHY_CONTROL_ADDR, control) != 0)
        return M2SDR_ERR_IO;
    return M2SDR_ERR_OK;
#else
    (void)enable;
    (void)control;
    (void)mask;
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

/* Read back the RFIC PHY TX data to RX data loopback state. */
int m2sdr_get_rfic_data_loopback(struct m2sdr_dev *dev, bool *enabled)
{
    uint32_t control = 0;
    uint32_t mask;

    if (!dev || !enabled)
        return M2SDR_ERR_INVAL;

#if defined(CSR_AD9361_PHY_CONTROL_ADDR) && \
    defined(CSR_AD9361_PHY_CONTROL_LOOPBACK_OFFSET) && \
    defined(CSR_AD9361_PHY_CONTROL_LOOPBACK_SIZE)
    mask = ((1u << CSR_AD9361_PHY_CONTROL_LOOPBACK_SIZE) - 1u) <<
        CSR_AD9361_PHY_CONTROL_LOOPBACK_OFFSET;
    if (m2sdr_reg_read(dev, CSR_AD9361_PHY_CONTROL_ADDR, &control) != 0)
        return M2SDR_ERR_IO;
    *enabled = (control & mask) != 0;
    return M2SDR_ERR_OK;
#else
    (void)control;
    (void)mask;
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

/* Return the FPGA streaming datapath to the neutral state expected by normal
 * RF use and standalone diagnostics. This intentionally does not touch AD9361
 * RF state; use m2sdr_apply_config() or RF setters for that. */
int m2sdr_reset_datapath(struct m2sdr_dev *dev)
{
    int status = M2SDR_ERR_OK;

    if (!dev)
        return M2SDR_ERR_INVAL;

    switch (dev->transport) {
    case M2SDR_TRANSPORT_LITEPCIE:
        m2sdr_reset_keep_error(m2sdr_set_dma_loopback(dev, false), &status);
        break;

    case M2SDR_TRANSPORT_LITEETH:
        m2sdr_reset_keep_error(m2sdr_liteeth_rx_stream_deactivate(dev), &status);
        m2sdr_reset_keep_error(m2sdr_liteeth_tx_stream_deactivate(dev), &status);
#ifdef CSR_CROSSBAR_MUX_SEL_ADDR
        if (m2sdr_reg_write(dev, CSR_CROSSBAR_MUX_SEL_ADDR, 0) != 0)
            m2sdr_reset_keep_error(M2SDR_ERR_IO, &status);
#endif
#ifdef CSR_CROSSBAR_DEMUX_SEL_ADDR
        if (m2sdr_reg_write(dev, CSR_CROSSBAR_DEMUX_SEL_ADDR, 0) != 0)
            m2sdr_reset_keep_error(M2SDR_ERR_IO, &status);
#endif
        break;
    }

    m2sdr_reset_keep_error(m2sdr_set_txrx_loopback(dev, false), &status);
    m2sdr_reset_keep_error(m2sdr_set_rfic_data_loopback(dev, false), &status);
    m2sdr_reset_keep_error(m2sdr_set_fpga_prbs_tx(dev, false), &status);
    m2sdr_reset_keep_error(m2sdr_set_rx_header(dev, false, false), &status);
    m2sdr_reset_keep_error(m2sdr_set_tx_header(dev, false), &status);
    m2sdr_reset_keep_error(m2sdr_set_bitmode(dev, false), &status);
    {
        /* Back to legacy RX frames (VRT off, 1022-word frames) on gateware with VRT. */
        int rc = m2sdr_set_rx_vrt(dev, false, 0, 0);
        if (rc != M2SDR_ERR_UNSUPPORTED)
            m2sdr_reset_keep_error(rc, &status);
    }

    return status;
}

/* The gateware resets frame_cycles to one 8192-byte DMA buffer, but the kernel buffer size is a
 * per-channel module parameter (dma_buffer_size). Size the frame to this channel's actual buffer so
 * each buffer carries exactly one header at its start; otherwise larger buffers get headers
 * in the middle of their payload. */
static int m2sdr_set_header_frame_cycles(struct m2sdr_dev *dev, uint32_t addr, bool rx)
{
    struct litepcie_ioctl_mmap_dma_info info;
    uint32_t word_bytes   = 8; /* 64-bit stream words, 2 header words. */
    uint32_t header_words = 2;
    uint64_t buf_size;

    if (dev->transport != M2SDR_TRANSPORT_LITEPCIE || dev->fd < 0)
        return M2SDR_ERR_OK;
    if (ioctl(dev->fd, LITEPCIE_IOCTL_MMAP_DMA_INFO, &info) < 0)
        return M2SDR_ERR_IO;
    buf_size = rx ? info.dma_rx_buf_size : info.dma_tx_buf_size;
#ifdef CSR_CAPABILITY_FEATURES_RFIC_OVERSAMPLING_OFFSET
    {
        struct m2sdr_capabilities caps;
        if (m2sdr_get_capabilities(dev, &caps) == M2SDR_ERR_OK &&
            (caps.features & M2SDR_FEATURE_RFIC_OVERSAMPLING)) {
            word_bytes   = 16; /* 128-bit stream words, 1 header word. */
            header_words = 1;
        }
    }
#endif
#if defined(CSR_VRT_RX_BASE)
    /* VITA 49.2 framing: m2sdr_set_rx_vrt() owns the frame length (the packet prologue and trailer
     * take more words than the header). */
    if (rx) {
        struct m2sdr_capabilities caps;
        uint32_t control = 0;
        if (m2sdr_get_capabilities(dev, &caps) == M2SDR_ERR_OK && (caps.features & M2SDR_FEATURE_RX_VRT)) {
            if (m2sdr_reg_read(dev, CSR_VRT_RX_CONTROL_ADDR, &control) != 0)
                return M2SDR_ERR_IO;
            if (control & (1u << CSR_VRT_RX_CONTROL_ENABLE_OFFSET))
                return M2SDR_ERR_OK;
        }
    }
#endif
    if (buf_size / word_bytes <= header_words)
        return M2SDR_ERR_RANGE;
    return m2sdr_reg_write(dev, addr, (uint32_t)(buf_size / word_bytes - header_words)) != 0 ?
        M2SDR_ERR_IO : M2SDR_ERR_OK;
}

/* Enable or disable RX-side DMA headers and remember whether the sync API
 * should strip them before returning samples to the caller. */
int m2sdr_set_rx_header(struct m2sdr_dev *dev, bool enable, bool strip_header)
{
    int rc;

    if (!dev)
        return M2SDR_ERR_INVAL;

    dev->rx_header_enable = enable ? 1 : 0;
    dev->rx_strip_header  = strip_header ? 1 : 0;

    if (enable && (rc = m2sdr_set_header_frame_cycles(dev, CSR_HEADER_RX_FRAME_CYCLES_ADDR, true)) != M2SDR_ERR_OK)
        return rc;
    if (m2sdr_reg_write(dev, CSR_HEADER_RX_CONTROL_ADDR,
        (1 << CSR_HEADER_RX_CONTROL_ENABLE_OFFSET) |
        ((enable ? 1 : 0) << CSR_HEADER_RX_CONTROL_HEADER_ENABLE_OFFSET)) != 0)
        return M2SDR_ERR_IO;
    return M2SDR_ERR_OK;
}

/* Enable or disable TX-side insertion of the FPGA DMA header. */
int m2sdr_set_tx_header(struct m2sdr_dev *dev, bool enable)
{
    int rc;

    if (!dev)
        return M2SDR_ERR_INVAL;

    dev->tx_header_enable = enable ? 1 : 0;

    if (enable && (rc = m2sdr_set_header_frame_cycles(dev, CSR_HEADER_TX_FRAME_CYCLES_ADDR, false)) != M2SDR_ERR_OK)
        return rc;
    if (m2sdr_reg_write(dev, CSR_HEADER_TX_CONTROL_ADDR,
        (1 << CSR_HEADER_TX_CONTROL_ENABLE_OFFSET) |
        ((enable ? 1 : 0) << CSR_HEADER_TX_CONTROL_HEADER_ENABLE_OFFSET)) != 0)
        return M2SDR_ERR_IO;
    return M2SDR_ERR_OK;
}

/* Configure GPIO ownership, loopback mode, and the data source selection. */
int m2sdr_gpio_config(struct m2sdr_dev *dev, bool enable, bool loopback, bool source_csr)
{
    if (!dev)
        return M2SDR_ERR_INVAL;

#ifdef CSR_GPIO_BASE
    uint32_t control = 0;

    if (m2sdr_reg_read(dev, CSR_GPIO_CONTROL_ADDR, &control) != 0)
        return M2SDR_ERR_IO;

    if (enable) {
        control |= (1 << CSR_GPIO_CONTROL_ENABLE_OFFSET);

        /* Loopback and source selection are meaningful only while GPIO control
         * is owned by the CSR path. */
        if (loopback)
            control |= (1 << CSR_GPIO_CONTROL_LOOPBACK_OFFSET);
        else
            control &= ~(1 << CSR_GPIO_CONTROL_LOOPBACK_OFFSET);

        if (source_csr)
            control |= (1 << CSR_GPIO_CONTROL_SOURCE_OFFSET);
        else
            control &= ~(1 << CSR_GPIO_CONTROL_SOURCE_OFFSET);
    } else {
        control &= ~(1 << CSR_GPIO_CONTROL_ENABLE_OFFSET);
    }

    if (m2sdr_reg_write(dev, CSR_GPIO_CONTROL_ADDR, control) != 0)
        return M2SDR_ERR_IO;
    return M2SDR_ERR_OK;
#else
    (void)enable;
    (void)loopback;
    (void)source_csr;
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

/* Drive the 4-bit GPIO output and output-enable fields. */
int m2sdr_gpio_write(struct m2sdr_dev *dev, uint8_t value, uint8_t oe)
{
    if (!dev)
        return M2SDR_ERR_INVAL;

#ifdef CSR_GPIO_BASE
    if (m2sdr_reg_write(dev, CSR_GPIO__O_ADDR, value & 0xF) != 0)
        return M2SDR_ERR_IO;
    if (m2sdr_reg_write(dev, CSR_GPIO_OE_ADDR, oe & 0xF) != 0)
        return M2SDR_ERR_IO;
    return M2SDR_ERR_OK;
#else
    (void)value;
    (void)oe;
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

/* Read the current 4-bit GPIO input value. */
int m2sdr_gpio_read(struct m2sdr_dev *dev, uint8_t *value)
{
    if (!dev || !value)
        return M2SDR_ERR_INVAL;

#ifdef CSR_GPIO_BASE
    uint32_t v = 0;

    if (m2sdr_reg_read(dev, CSR_GPIO__I_ADDR, &v) != 0)
        return M2SDR_ERR_IO;

    *value = v & 0xF;
    return M2SDR_ERR_OK;
#else
    return M2SDR_ERR_UNSUPPORTED;
#endif
}
