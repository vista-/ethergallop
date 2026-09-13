#include <inttypes.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "connect.h"
#include "diag_cmd.h"
#include "rfc2544.h"
#include "rfc2544_engine.h"
#include "oam.h"
#include "probe.h"
#include "throughput.h"
#include "latency.h"
#include "frameloss.h"
#include "backtoback.h"

static const char *TAG = "rfc2544";

// How long to let the DUT settle into loopback mode after the OAM
// trigger before the probe starts knocking. OAM Loopback Control
// isn't acknowledged, so this is a guess, not a handshake.
#define RFC2544_OAM_SETTLE_MS 500

// RFC2544's standard test frame sizes -- array size is checked
// against RFC2544_NUM_FRAME_SIZES (rfc2544.h) at compile time.
static const uint16_t RFC2544_FRAME_SIZES[RFC2544_NUM_FRAME_SIZES] = { 64, 128, 256, 512, 1024, 1280, 1518 };

static esp_eth_handle_t s_eth_handle;
static SemaphoreHandle_t s_trigger;
static bool s_ran; // suite runs once, not on every link flap -- see rfc2544_start()'s doc comment

// Last completed pass, exposed via rfc2544_get_report(). Written
// only by rfc2544_task, once per pass -- see the ponytail note on
// rfc2544_get_report() in rfc2544.h.
static rfc2544_report_t s_report;

static void log_size_result(const rfc2544_size_result_t *r)
{
    ESP_LOGI(TAG, "  [%u B] throughput=%.1f%% (~%" PRIu32 " fps)",
             r->frame_size, r->throughput.pct_of_line_rate, r->throughput.fps);
    if (r->latency.ran) {
        ESP_LOGI(TAG, "  [%u B] latency RTT min/avg/max=%.2f/%.2f/%.2fms",
                 r->frame_size, r->latency.rtt_min_ms, r->latency.rtt_avg_ms, r->latency.rtt_max_ms);
    }
    if (r->frameloss.ran) {
        for (int i = 0; i < RFC2544_FL_MAX_STEPS; i++) {
            ESP_LOGI(TAG, "  [%u B] frame loss @%u%%: %.2f%%",
                     r->frame_size, r->frameloss.steps[i].load_pct, r->frameloss.steps[i].loss_pct);
        }
    }
    if (r->backtoback.ran) {
        ESP_LOGI(TAG, "  [%u B] back-to-back max burst=%" PRIu32 " frames",
                 r->frame_size, r->backtoback.max_burst_frames);
    }
}

static void rfc2544_log_report(const rfc2544_report_t *r)
{
    ESP_LOGI(TAG, "=== RFC2544 report (uptime %" PRIu32 "s) ===", r->uptime_s);
    ESP_LOGI(TAG, "  OAM trigger sent=%s, loopback probe=%s",
             r->oam_triggered ? "yes" : "no", r->loopback_probe_ok ? "OK" : "FAILED");
    for (int i = 0; i < RFC2544_NUM_FRAME_SIZES; i++) {
        if (r->sizes[i].frame_size != 0) log_size_result(&r->sizes[i]);
    }
    ESP_LOGI(TAG, "=== end report (struct is %u bytes, BLE-ready) ===", (unsigned)sizeof(*r));
}

const rfc2544_report_t *rfc2544_get_report(void)
{
    return &s_report;
}

static void run_suite(void)
{
    rfc2544_report_t report = { .uptime_s = (uint32_t)(esp_timer_get_time() / 1000000) };

    eth_speed_t speed = ETH_SPEED_100M;
    esp_eth_ioctl(s_eth_handle, ETH_CMD_G_SPEED, &speed);
    uint32_t line_rate_bps = (speed == ETH_SPEED_100M) ? 100000000 : 10000000;

    ESP_LOGI(TAG, "=== RFC2544 suite starting (line rate %" PRIu32 " Mbps) ===", line_rate_bps / 1000000);

    report.oam_triggered = rfc2544_oam_trigger_remote_loopback();
    vTaskDelay(pdMS_TO_TICKS(RFC2544_OAM_SETTLE_MS));

    report.loopback_probe_ok = rfc2544_probe_loopback();
    if (!report.loopback_probe_ok) {
        ESP_LOGE(TAG, "Loopback probe failed -- is the remote DUT port set to loop this port back? "
                       "Aborting RFC2544 suite.");
        s_report = report;
        rfc2544_log_report(&report);
        return;
    }
    ESP_LOGI(TAG, "Loopback probe OK -- proceeding with RFC2544 subtests");

    for (size_t i = 0; i < RFC2544_NUM_FRAME_SIZES; i++) {
        uint16_t size = RFC2544_FRAME_SIZES[i];
        ESP_LOGI(TAG, "--- frame size %u bytes ---", size);

        rfc2544_size_result_t *sr = &report.sizes[i];
        sr->frame_size = size;
        float throughput_pct = rfc2544_throughput_test(size, line_rate_bps, &sr->throughput);
        rfc2544_latency_test(size, line_rate_bps, throughput_pct, &sr->latency);
        rfc2544_frameloss_test(size, line_rate_bps, &sr->frameloss);
        rfc2544_backtoback_test(size, &sr->backtoback);
    }

    s_report = report; // single writer, one-shot publish -- see rfc2544.h
    rfc2544_log_report(&report);
    ESP_LOGI(TAG, "=== RFC2544 suite complete ===");
}

static void rfc2544_task(void *arg)
{
    for (;;) {
        xSemaphoreTake(s_trigger, portMAX_DELAY);
        run_suite();
    }
}

static void connect_event_handler(connect_event_t event, void *ctx)
{
    if (event == CONNECT_EVENT_LINK_UP && !s_ran) {
        s_ran = true;
        xSemaphoreGive(s_trigger);
    }
    // No LINK_DOWN handling: a run already in progress isn't force-
    // aborted, same reasoning as netdiag's STUN test -- each trial
    // has its own bounded rx_grace_ms and will finish on its own.
}

// Manual re-run trigger, independent of s_ran -- diag_cmd_run("rfc2544")
// works whether or not the automatic first-LINK_UP run already fired.
static void cmd_trigger(void *ctx)
{
    xSemaphoreGive(s_trigger);
}

void rfc2544_start(esp_eth_handle_t eth_handle)
{
    s_eth_handle = eth_handle;
    s_trigger = xSemaphoreCreateBinary();
    ESP_ERROR_CHECK(rfc2544_engine_start(eth_handle));
    xTaskCreate(rfc2544_task, "rfc2544", 4096, NULL, 5, NULL);
    connect_register_event_cb(connect_event_handler, NULL);
    diag_cmd_register("rfc2544", "Run the RFC2544 benchmark suite", cmd_trigger, NULL);
}
