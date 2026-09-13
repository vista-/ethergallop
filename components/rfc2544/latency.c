#include "esp_log.h"
#include "rfc2544_engine.h"
#include "latency.h"

static const char *TAG = "rfc2544/latency";

#define RFC2544_LAT_FRAME_COUNT  100
#define RFC2544_LAT_RX_GRACE_MS  300
#define RFC2544_LAT_MIN_FPS      10.0 // floor used when throughput_pct came back 0 -- still take a reading

void rfc2544_latency_test(uint16_t frame_size, uint32_t line_rate_bps, float throughput_pct,
                           rfc2544_latency_result_t *out)
{
    double fps = rfc2544_max_fps(frame_size, line_rate_bps) * throughput_pct;
    if (fps < RFC2544_LAT_MIN_FPS) fps = RFC2544_LAT_MIN_FPS;

    rfc2544_trial_cfg_t cfg = {
        .frame_count = RFC2544_LAT_FRAME_COUNT,
        .frame_size = frame_size,
        .interframe_gap_us = (uint32_t)(1000000.0 / fps),
        .rx_grace_ms = RFC2544_LAT_RX_GRACE_MS,
    };
    rfc2544_trial_result_t res;
    if (!rfc2544_run_trial(&cfg, &res) || res.received == 0) {
        ESP_LOGW(TAG, "Latency @%u B: no replies received", frame_size);
        return;
    }

    ESP_LOGI(TAG, "Latency @%u B, ~%.0f fps: RTT min/avg/max=%.2f/%.2f/%.2fms (~one-way avg %.2fms)",
             frame_size, fps, res.rtt_min_ms, res.rtt_avg_ms, res.rtt_max_ms, res.rtt_avg_ms / 2.0f);

    if (out) {
        *out = (rfc2544_latency_result_t){
            .ran = true,
            .rtt_min_ms = res.rtt_min_ms,
            .rtt_avg_ms = res.rtt_avg_ms,
            .rtt_max_ms = res.rtt_max_ms,
        };
    }
}
