// Stub build of ptp_probe for targets without scrambletools/esp_ptp
// (currently: everything except esp32p4/esp32c6). Satisfies the same
// public API as ptp_probe.c so main/diag_cmd/connect don't need any
// target-specific handling -- the report just always reads as
// "not supported on this platform."

#include "ptp_probe.h"
#include "diag_cmd.h"

static ptp_probe_report_t s_report = {
    .uptime_s = 0,
    .hw_clock_backend = false,
    .daemon_started = false,
    .ptp_detected = false,
    .btc_priority1 = 0,
    .path_delay_ns = 0,
    .local_ptp_time_ns = 0,
};

const ptp_probe_report_t *ptp_probe_get_report(void)
{
    return &s_report;
}


static void cmd_trigger(void *ctx)
{
    (void)ctx;
    // no-op: PTP not supported on this platform
}

esp_err_t ptp_probe_start(bool use_software_clock)
{
    diag_cmd_register("ptp", "PTP probe stub", cmd_trigger, NULL);
    // deliberately not subscribing to connect's event pub-sub --
    // there's nothing for it to trigger on this platform
    return ESP_OK;
}