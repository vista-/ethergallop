#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Values are copied under the report lock. The wire encoder owns layout.
typedef enum {
    TEST_WAITING, TEST_RUNNING, TEST_DONE, TEST_DNS, TEST_SETUP, TEST_TIMEOUT,
    TEST_NO_GATEWAY, TEST_CAPTIVE, TEST_IO,
} netdiag_status_t;

typedef struct {
    netdiag_status_t status;
    uint32_t sent, received;
    float loss_pct;
    float rtt_min_ms, rtt_avg_ms, rtt_max_ms, jitter_ms;
} netdiag_ping_result_t;

typedef struct {
    netdiag_status_t status;
    bool ok;
    uint16_t port;
    float connect_ms;
} netdiag_tcp_result_t;

typedef struct {
    netdiag_status_t status;
    uint32_t sent, received, out_of_order;
    float loss_pct, ooo_pct;
    float rtt_min_ms, rtt_avg_ms, rtt_max_ms, jitter_ms;
} netdiag_stun_result_t;

typedef struct {
    netdiag_status_t status;
    bool ipv4_ok, ipv6_ok;
    char ipv4[16]; // "255.255.255.255"
    char ipv6[40]; // full (uncompressed) textual form
} netdiag_ext_ip_result_t;

typedef struct {
    bool ran;
    netdiag_status_t status;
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

enum { PING_GATEWAY, PING_DIRECT, PING_HOST, PING_COUNT };

typedef struct {
    char ping_ipv4[16], ping_ipv6[46], dns_tcp_host[254];
} netdiag_targets_t;

typedef enum { TARGET_PING4, TARGET_PING6, TARGET_DNS80 } netdiag_target_t;
void netdiag_copy_targets(netdiag_targets_t *out);
esp_err_t netdiag_set_target(netdiag_target_t target, const char *value);

typedef struct {
    uint32_t address_id, run_id;
    int64_t started_ms;
    netdiag_family_state_t state;
    netdiag_targets_t targets;
    netdiag_ping_result_t ping[PING_COUNT];
    netdiag_status_t portal_status;
    netdiag_captive_status_t captive_portal;
    netdiag_tcp_result_t tcp;
    netdiag_stun_result_t stun;
    netdiag_ext_ip_result_t external;
    netdiag_pmtud_result_t pmtud;
} netdiag_family_t;

void netdiag_copy_family(bool ipv6, netdiag_family_t *out);

typedef void (*netdiag_report_cb_t)(void *ctx);
esp_err_t netdiag_register_report_cb(netdiag_report_cb_t cb, void *ctx);

// Starts one coalescing worker for each family and registers the console command.
esp_err_t netdiag_start(void);

#ifdef __cplusplus
}
#endif
