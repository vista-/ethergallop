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
 * straight into a BLE GATT characteristic later (S31 build); no
 * dynamic allocation, no strings beyond fixed buffers.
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
    uint16_t pmtu; // discovered path MTU in bytes, valid only if ok
    int error;     // errno captured at the point of failure; 0 if ok or not run
} netdiag_pmtud_result_t;

typedef struct {
    uint32_t uptime_s; // seconds since boot at the time this pass ran
    netdiag_ping_result_t ping_gw;
    netdiag_ping_result_t ping_1111;
    netdiag_ping_result_t ping_google;
    netdiag_tcp_result_t tcp_google_80;
    netdiag_stun_result_t stun;
    netdiag_ext_ip_result_t ext_ip;
    netdiag_pmtud_result_t pmtud;
} netdiag_report_t;

#pragma pack(pop)

/**
 * Returns the most recently completed diagnostic pass. Report is
 * only swapped in whole once a pass finishes, so this is always a
 * consistent snapshot, never a partial one mid-run.
 *
 * ponytail: single writer (netdiag_task), no lock. Fine for one
 * reader too (e.g. a future BLE read/notify handler on S31); add a
 * lock if a second concurrent reader shows up.
 */
const netdiag_report_t *netdiag_get_report(void);

/**
 * Starts netdiag's event-driven diagnostic runner: subscribes to
 * connect's link/IP events and runs a full pass (ping to gateway,
 * 1.1.1.1, google.com; TCP connect to google.com:80; STUN loss/RTT
 * probe; PMTUD to 1.1.1.1) every time a DHCPv4 lease is obtained -- never before,
 * since these are all IP-dependent tests. A run already in progress
 * when link drops is not force-aborted (each sub-test has its own
 * bounded timeout and will finish on its own); a new run simply
 * won't start again until GOT_IP fires again after the next LINK_UP.
 *
 * Call once, after connect_start(). Does not block. Returns an error
 * if its semaphore, task, command, or connect-event registration fails.
 */
esp_err_t netdiag_start(void);

#ifdef __cplusplus
}
#endif