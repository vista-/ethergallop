#include <inttypes.h>
#include "esp_log.h"
#include "rfc2544_engine.h"
#include "throughput.h"

static const char *TAG = "rfc2544/throughput";

// RFC2544 recommends a 60s trial duration; shortened here to keep a
// full 7-frame-size suite in the range of minutes -- see the
// ponytail note in rfc2544.h.
#define RFC2544_TP_TRIAL_MS    2000
#define RFC2544_TP_ITERATIONS  8
#define RFC2544_TP_RX_GRACE_MS 300

float rfc2544_throughput_test(uint16_t frame_size, uint32_t line_rate_bps, rfc2544_throughput_result_t *out)
{
    double max_fps = rfc2544_max_fps(frame_size, line_rate_bps);
    double lo = 0.0, hi = 1.0; // fraction of max_fps known to pass / fail

    for (int i = 0; i < RFC2544_TP_ITERATIONS; i++) {
        double mid = (lo + hi) / 2.0;
        double fps = max_fps * mid;
        if (fps < 1.0) fps = 1.0;

        uint32_t count = (uint32_t)(fps * (RFC2544_TP_TRIAL_MS / 1000.0));
        if (count < 1) count = 1;
        if (count > RFC2544_MAX_TRIAL_FRAMES) count = RFC2544_MAX_TRIAL_FRAMES;

        rfc2544_trial_cfg_t cfg = {
            .frame_count = count,
            .frame_size = frame_size,
            .interframe_gap_us = (uint32_t)(1000000.0 / fps),
            .rx_grace_ms = RFC2544_TP_RX_GRACE_MS,
        };
        rfc2544_trial_result_t res;
        if (!rfc2544_run_trial(&cfg, &res)) break;

        bool lossless = (res.received == res.sent);
        ESP_LOGI(TAG, "  trial %d: %.1f%% offered (%" PRIu32 " fps), %" PRIu32 "/%" PRIu32 " received %s",
                 i + 1, mid * 100, (uint32_t)fps, res.received, res.sent, lossless ? "(pass)" : "(loss)");

        if (lossless) lo = mid; else hi = mid;
    }

    ESP_LOGI(TAG, "Throughput @%u B: %.1f%% of line rate (~%.0f fps)", frame_size, lo * 100, max_fps * lo);

    if (out) {
        *out = (rfc2544_throughput_result_t){
            .ran = true,
            .pct_of_line_rate = (float)(lo * 100.0),
            .fps = (uint32_t)(max_fps * lo),
        };
    }

    return (float)lo;
}
