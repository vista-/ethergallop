#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ROUTE_PROBE_MAX_HOPS 64
#define ROUTE_PROBE_DISCOVERY_TTL 30
#define ROUTE_PROBE_HOST_MAX 254
#define ROUTE_PROBE_ADDRESS_MAX 46

typedef enum {
    ROUTE_PROBE_MODE_PING,
    ROUTE_PROBE_MODE_TRACEROUTE,
    ROUTE_PROBE_MODE_MTR,
} route_probe_mode_t;

typedef enum {
    ROUTE_PROBE_ECHO_REPLY,
    ROUTE_PROBE_TTL_EXCEEDED,
    ROUTE_PROBE_DEST_UNREACHABLE,
    ROUTE_PROBE_ICMP_ERROR,
    ROUTE_PROBE_TIMEOUT,
    ROUTE_PROBE_SEND_ERROR,
    ROUTE_PROBE_RESOLVE_ERROR,
} route_probe_status_t;

typedef struct {
    uint8_t ttl;
    route_probe_status_t status;
    char responder[ROUTE_PROBE_ADDRESS_MAX];
    float rtt_ms;
    int error_code;
} route_probe_hop_t;

typedef struct {
    bool valid;
    bool active;
    route_probe_mode_t mode;
    int family; /* AF_INET or AF_INET6 */
    uint32_t round;
    int error_code;
    char target[ROUTE_PROBE_HOST_MAX];
    uint16_t hop_count;
    route_probe_hop_t hops[ROUTE_PROBE_MAX_HOPS];
} route_probe_report_t;

typedef void (*route_probe_report_cb_t)(void *ctx);

esp_err_t route_probe_start(void);
esp_err_t route_probe_ping(const char *host, uint8_t ttl);
esp_err_t route_probe_traceroute(const char *host);
esp_err_t route_probe_mtr(const char *host);
esp_err_t route_probe_stop(void);
bool route_probe_copy_report(route_probe_report_t *report);
esp_err_t route_probe_register_report_cb(route_probe_report_cb_t cb, void *ctx);

const char *route_probe_mode_name(route_probe_mode_t mode);
const char *route_probe_status_name(route_probe_status_t status);

#ifdef __cplusplus
}
#endif
