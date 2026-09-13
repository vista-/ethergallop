#include <inttypes.h>
#include "esp_log.h"
#include "rfc2544_engine.h"
#include "probe.h"

static const char *TAG = "rfc2544/probe";

#define RFC2544_PROBE_FRAME_SIZE  64
#define RFC2544_PROBE_COUNT       10
#define RFC2544_PROBE_IFG_US      20000 // 20ms -- deliberately slow, this is a presence check not a load test
#define RFC2544_PROBE_RX_GRACE_MS 500

bool rfc2544_probe_loopback(void)
{
    rfc2544_trial_cfg_t cfg = {
        .frame_count = RFC2544_PROBE_COUNT,
        .frame_size = RFC2544_PROBE_FRAME_SIZE,
        .interframe_gap_us = RFC2544_PROBE_IFG_US,
        .rx_grace_ms = RFC2544_PROBE_RX_GRACE_MS,
    };
    rfc2544_trial_result_t res;
    if (!rfc2544_run_trial(&cfg, &res)) {
        return false;
    }

    ESP_LOGI(TAG, "Loopback probe: %" PRIu32 "/%" PRIu32 " frames returned", res.received, res.sent);
    return res.received * 2 >= res.sent; // strict majority -- proves a loop exists, doesn't grade it
}
