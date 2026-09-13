#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#pragma pack(push, 1)
typedef struct {
    uint32_t uptime_s;
    bool hw_clock_backend; // true = EMAC IEEE 1588 hardware, false = esp_ptp's software-disciplined clock
    bool daemon_started;
    bool ptp_detected;     // status.clock_source_valid was true at least once during the observation window
    uint8_t btc_id[8];     // best timetransmitter clock's identity -- valid only if ptp_detected
    uint8_t btc_priority1; // valid only if ptp_detected
    int64_t path_delay_ns; // valid only if ptp_detected
    int64_t local_ptp_time_ns; // last ptpd_now() reading taken during the observation window
} ptp_probe_report_t;
#pragma pack(pop)

const ptp_probe_report_t *ptp_probe_get_report(void);

/**
 * Starts an on-demand PTP presence/debug check: brings up the
 * scrambletools/esp_ptp (https://github.com/scrambletools/esp_ptp)
 * client daemon -- standard IEEE 1588 profile, client role only,
 * this never announces itself as a clock source or answers as a
 * BTC -- on the first GOT_IP after start, watches it for a fixed
 * window, then logs and publishes (via ptp_probe_get_report())
 * whether a PTP BTC (grandmaster, in esp_ptp's terminology "best
 * timetransmitter clock") was found on this port.
 *
 * use_software_clock selects the clock backend: false uses the
 * ESP32-P4 EMAC's IEEE 1588 hardware timestamp engine (the default
 * on that platform); true calls esp_ptp's ptp_clock_sw_init() to
 * force its software-disciplined clock instead. Note:
 * ptp_clock_sw_init() is genuinely part of esp_ptp but isn't in its
 * public header -- see the comment on its declaration in
 * ptp_probe.c for what that means for you.
 *
 * On ESP32-S3+W5500, `false` isn't a real option: the W5500 is a
 * plain SPI Ethernet MAC/PHY with no IEEE 1588 hardware timestamp
 * engine at all, so the software clock is the only backend that
 * exists on that platform. Callers must pass `true` unconditionally
 * on S3 -- this component doesn't enforce that itself (it has no
 * target awareness), so get it wrong at the call site and you'll
 * silently get nonsense timestamps rather than an error.
 *
 * GOT_IP is used as the trigger rather than LINK_UP (unlike lldp/
 * rfc2544 in this project): esp_ptp's default profile
 * (ptp_profile_standard) is UDP/multicast-based and needs an IP
 * address before the daemon can do anything useful. Switch to
 * ptp_profile_gptp via esp_ptp's own ptpd_set_profile() after this
 * starts if you want the L2/no-IP AVB profile instead -- not wired
 * up here since "verify a generic PTP grandmaster is present" is the
 * stated goal, not AVB/gPTP specifically.
 *
 * ponytail: this wraps esp_ptp's public API and adds as little of
 * its own logic as possible, per "well maintained component, don't
 * reimplement it" -- all client/server roles, BTCA, and timestamping
 * live in esp_ptp; this component only decides when to start it and
 * reports back in this project's own conventions.
 */
esp_err_t ptp_probe_start(bool use_software_clock);

#ifdef __cplusplus
}
#endif
