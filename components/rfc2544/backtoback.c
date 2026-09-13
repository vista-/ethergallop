#include <inttypes.h>
#include "esp_log.h"
#include "rfc2544_engine.h"
#include "backtoback.h"

static const char *TAG = "rfc2544/backtoback";

#define RFC2544_BTB_MAX_FRAMES  2000
#define RFC2544_BTB_ITERATIONS  8
#define RFC2544_BTB_RX_GRACE_MS 500

void rfc2544_backtoback_test(uint16_t frame_size, rfc2544_backtoback_result_t *out)
{
    uint32_t lo = 0, hi = RFC2544_BTB_MAX_FRAMES;

    for (int i = 0; i < RFC2544_BTB_ITERATIONS; i++) {
        uint32_t mid = (lo + hi + 1) / 2;
        if (mid == 0) break;

        rfc2544_trial_cfg_t cfg = {
            .frame_count = mid,
            .frame_size = frame_size,
            .interframe_gap_us = 0, // back-to-back -- see the ceiling note in this file's header
            .rx_grace_ms = RFC2544_BTB_RX_GRACE_MS,
        };
        rfc2544_trial_result_t res;
        if (!rfc2544_run_trial(&cfg, &res)) break;

        bool lossless = (res.received == res.sent);
        ESP_LOGI(TAG, "  trial %d: %" PRIu32 " frames %s", i + 1, mid, lossless ? "(pass)" : "(loss)");

        if (lossless) lo = mid; else hi = mid - 1;
    }

    ESP_LOGI(TAG, "Back-to-back @%u B: %" PRIu32 " frames max burst, zero loss", frame_size, lo);

    if (out) {
        *out = (rfc2544_backtoback_result_t){ .ran = true, .max_burst_frames = lo };
    }
}
