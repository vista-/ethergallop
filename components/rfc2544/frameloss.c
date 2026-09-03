#include <inttypes.h>
#include "esp_log.h"
#include "rfc2544_engine.h"
#include "frameloss.h"

static const char *TAG = "rfc2544/frameloss";

#define RFC2544_FL_TRIAL_MS    1000
#define RFC2544_FL_RX_GRACE_MS 300

static const int RFC2544_FL_LOAD_PCT[] = { 100, 90, 80, 70, 60, 50 };
#define RFC2544_FL_NUM_STEPS (sizeof(RFC2544_FL_LOAD_PCT) / sizeof(RFC2544_FL_LOAD_PCT[0]))

void rfc2544_frameloss_test(uint16_t frame_size, uint32_t line_rate_bps)
{
    double max_fps = rfc2544_max_fps(frame_size, line_rate_bps);

    ESP_LOGI(TAG, "Frame loss rate @%u B:", frame_size);
    for (size_t i = 0; i < RFC2544_FL_NUM_STEPS; i++) {
        double fps = max_fps * RFC2544_FL_LOAD_PCT[i] / 100.0;
        if (fps < 1.0) fps = 1.0;

        uint32_t count = (uint32_t)(fps * (RFC2544_FL_TRIAL_MS / 1000.0));
        if (count < 1) count = 1;
        if (count > RFC2544_MAX_TRIAL_FRAMES) count = RFC2544_MAX_TRIAL_FRAMES;

        rfc2544_trial_cfg_t cfg = {
            .frame_count = count,
            .frame_size = frame_size,
            .interframe_gap_us = (uint32_t)(1000000.0 / fps),
            .rx_grace_ms = RFC2544_FL_RX_GRACE_MS,
        };
        rfc2544_trial_result_t res;
        if (!rfc2544_run_trial(&cfg, &res)) continue;

        ESP_LOGI(TAG, "  %3d%% load (~%" PRIu32 " fps): loss=%.2f%% (%" PRIu32 "/%" PRIu32 ")",
                 RFC2544_FL_LOAD_PCT[i], (uint32_t)fps, res.loss_pct, res.received, res.sent);
    }
}