#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Fixed-size, packed diagnostic report -- one pass's worth of
 * results. Packed and pointer-free on purpose so it can be memcpy'd
 * into transport-independent output formats; no dynamic allocation,
 * no strings beyond fixed buffers.
 */
#pragma pack(push, 1)

typedef struct {
    bool ran;
    uint32_t sent, received;
    float loss_pct;
    float rtt_min_ms, rtt_avg_ms, rtt_max_ms, jitter_ms;
} netdiag_ping_result_t;

typedef struct {
    bool ran;
    bool ok;
    uint16_t port;
    float connect_ms;
} netdiag_tcp_result_t;

typedef struct {
    bool ran;
    uint32_t sent, received, out_of_order;
    float loss_pct, ooo_pct;
    float rtt_min_ms, rtt_avg_ms, rtt_max_ms, jitter_ms;
} netdiag_stun_result_t;

typedef struct {
    bool ran;
    bool ipv4_ok, ipv6_ok;
    char ipv4[16]; // "255.255.255.255"
    char ipv6[40]; // full (uncompressed) textual form
} netdiag_ext_ip_result_t;

typedef struct {
    bool ran;
    bool ok;
    uint16_t pmtu; // IP path MTU in bytes; valid only if ok
    int error;     // errno captured at the point of failure; 0 if ok or not run
} netdiag_pmtud_result_t;

typedef enum {
    NETDIAG_CAPTIVE_UNKNOWN,
    NETDIAG_CAPTIVE_NOT_DETECTED,
    NETDIAG_CAPTIVE_DETECTED,
} netdiag_captive_status_t;

typedef enum {
    NETDIAG_FAMILY_PENDING,
    NETDIAG_FAMILY_COMPLETE,
    NETDIAG_FAMILY_NOT_APPLICABLE,
} netdiag_family_state_t;

typedef struct {
    uint32_t uptime_s; // seconds since boot at the time this pass ran
    netdiag_family_state_t ipv4_state;
    netdiag_family_state_t ipv6_state;
    netdiag_captive_status_t captive_portal;
    netdiag_ping_result_t ping_gw;
    netdiag_ping_result_t ping_1111;
    netdiag_ping_result_t ping_google;
    netdiag_tcp_result_t tcp_google_80;
    netdiag_stun_result_t stun;
    netdiag_ext_ip_result_t ext_ip;
    netdiag_pmtud_result_t pmtud;
    netdiag_ping_result_t ping_gw_v6;
    netdiag_ping_result_t ping_1111_v6;
    netdiag_ping_result_t ping_google_v6;
    netdiag_tcp_result_t tcp_google_80_v6;
    netdiag_ext_ip_result_t ext_ip_v6;
    netdiag_pmtud_result_t pmtud_v6;
} netdiag_report_t;

#pragma pack(pop)

/**
 * Returns the latest diagnostic report. Family state shows whether each
 * address family is pending, complete, or not applicable. A captive portal
 * result may stop a pass early; later tests then remain ran=false.
 *
 * ponytail: single writer; consumers needing a consistent snapshot
 * should use netdiag_copy_report().
 */
const netdiag_report_t *netdiag_get_report(void);
bool netdiag_copy_report(netdiag_report_t *report);

typedef void (*netdiag_report_cb_t)(void *ctx);
esp_err_t netdiag_register_report_cb(netdiag_report_cb_t cb, void *ctx);

/**
 * Starts netdiag's event-driven diagnostic runner: subscribes to
 * connect's link/IP events and runs each family's tests when that
 * family acquires a usable address. A manual pass skips unavailable
 * families. A run in progress when link drops is not force-aborted;
 * generation checks discard its stale result.
 *
 * Call once, after connect_start(). Does not block. Returns an error
 * if its semaphore, task, command, or connect-event registration fails.
 */
esp_err_t netdiag_start(void);

#ifdef __cplusplus
}
#endif
