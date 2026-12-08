#include <string.h>
#include <inttypes.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "connect.h"
#include "diag_cmd.h"
#if CONFIG_IDF_TARGET_ESP32P4 || CONFIG_IDF_TARGET_ESP32C6
#include "esp_ptp.h"
#endif

#include "ptp_probe.h"

static const char *TAG = "ptp_probe";

// How long to watch the daemon before declaring a verdict. esp_ptp's
// Announce interval defaults to several seconds, so this needs to
// comfortably cover a few Announce/BTCA cycles even if the first one
// is lost.
#define PTP_PROBE_OBSERVE_MS 15000
#define PTP_PROBE_POLL_MS    1000

// Same esp_netif ifkey used for the L2TAP binds elsewhere in this
// project (lldp.c, rfc2544_engine.c) -- ptpd_start() takes a plain
// interface name string, confirmed against esp_ptp's public header.
#define PTP_PROBE_IFNAME "ETH_DEF"

// ptp_clock_sw_init() selects the software clock backend for
// ptpd_now(). It's a real exported symbol in esp_ptp (defined in
// ptp_clock_sw.c, used internally by e.g. the Wi-Fi FTM medium on
// chips without EMAC 1588 hardware), but esp_ptp's own internal
// ptp.h marks it "visible only within the esp_ptp component, not
// part of the public esp_ptp.h surface" -- so it isn't declared in
// the public header we include above, and that internal header
// isn't installed as a usable include path from outside the
// component. Declared here instead of copying esp_ptp's internal
// header in. This is a deliberate reach past esp_ptp's public API
// to satisfy the hardware/software toggle -- it isn't covered by
// their stability guarantees, so a future esp_ptp release could
// rename or remove it without that showing up as a public API
// break on their end. If that ever happens, the fix is just
// updating this one declaration to match.
extern int ptp_clock_sw_init(const struct timespec *initial_ts);

static SemaphoreHandle_t s_trigger;
static bool s_use_sw_clock;
static bool s_ran; // probe runs once, not on every GOT_IP -- same reasoning as rfc2544's s_ran
static ptp_probe_report_t s_report;
static portMUX_TYPE s_report_lock = portMUX_INITIALIZER_UNLOCKED;
static ptp_probe_update_cb_t s_update;
static void *s_update_ctx;

esp_err_t ptp_probe_get_report(ptp_probe_report_t *out)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&s_report_lock); *out = s_report; portEXIT_CRITICAL(&s_report_lock);
    return ESP_OK;
}

void ptp_probe_register_update_cb(ptp_probe_update_cb_t cb, void *ctx)
{
    portENTER_CRITICAL(&s_report_lock); s_update=cb; s_update_ctx=ctx; portEXIT_CRITICAL(&s_report_lock);
    if (cb) cb(ctx);
}

static void publish_report(const ptp_probe_report_t *report)
{
    ptp_probe_update_cb_t cb; void *ctx;
    portENTER_CRITICAL(&s_report_lock); s_report=*report; cb=s_update; ctx=s_update_ctx; portEXIT_CRITICAL(&s_report_lock);
    if (cb) cb(ctx);
}

static void run_probe(void)
{
    ptp_probe_report_t report = {
        .uptime_s = (uint32_t)(esp_timer_get_time() / 1000000),
        .hw_clock_backend = !s_use_sw_clock,
    };

    if (s_use_sw_clock) {
        // NULL initial_ts -- esp_ptp starts the software clock at 0
        // and lets the daemon's servo discipline it from there.
        int err = ptp_clock_sw_init(NULL);
        if (err) {
            ESP_LOGE(TAG, "ptp_clock_sw_init failed (%d)", err);
            publish_report(&report);
            return;
        }
        ESP_LOGI(TAG, "PTP clock backend: software (disciplined esp_timer)");
    } else {
        ESP_LOGI(TAG, "PTP clock backend: hardware (EMAC IEEE 1588)");
    }

    int pid = ptpd_start(PTP_PROBE_IFNAME);
    if (pid < 0) {
        ESP_LOGE(TAG, "ptpd_start failed (%d) -- is esp_ptp already running on this port?", pid);
        publish_report(&report);
        return;
    }
    report.daemon_started = true;
    ESP_LOGI(TAG, "esp_ptp client started (pid %d), observing for %dms", pid, PTP_PROBE_OBSERVE_MS);

    // Client-only: never calls ptpd_set_profile() to switch roles or
    // touches BTCA priorities -- esp_ptp defaults to ptp_profile_standard
    // and a client (slave) role, which is all "verify PTP is present
    // on this port" needs.

    int elapsed_ms = 0;
    while (elapsed_ms < PTP_PROBE_OBSERVE_MS) {
        vTaskDelay(pdMS_TO_TICKS(PTP_PROBE_POLL_MS));
        elapsed_ms += PTP_PROBE_POLL_MS;

        struct ptpd_status_s status;
        if (ptpd_status(pid, &status) == 0 && status.clock_source_valid) {
            report.ptp_detected = true;
            memcpy(report.btc_id, status.clock_source_info.btc_id, sizeof(report.btc_id));
            report.btc_priority1 = (uint8_t)status.clock_source_info.priority1;
            report.path_delay_ns = status.path_delay_ns;
        }

        struct timespec ts;
        if (ptpd_now(&ts) == 0) {
            report.local_ptp_time_ns = (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
        }
    }

    ESP_LOGI(TAG, "=== PTP probe result ===");
    ESP_LOGI(TAG, "  PTP detected: %s", report.ptp_detected ? "yes" : "no");
    if (report.ptp_detected) {
        ESP_LOGI(TAG, "  BTC id: %02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x (priority1=%u)",
                 report.btc_id[0], report.btc_id[1], report.btc_id[2], report.btc_id[3],
                 report.btc_id[4], report.btc_id[5], report.btc_id[6], report.btc_id[7],
                 report.btc_priority1);
        ESP_LOGI(TAG, "  path delay: %" PRIi64 " ns", report.path_delay_ns);
    }
    ESP_LOGI(TAG, "  clock backend: %s", report.hw_clock_backend ? "hardware (EMAC 1588)" : "software");
    ESP_LOGI(TAG, "  local PTP time: %" PRIi64 " ns since epoch", report.local_ptp_time_ns);
    ESP_LOGI(TAG, "========================");

    ptpd_stop(pid);
    report.state = report.ptp_detected ? PTP_PROBE_ESTIMATING : PTP_PROBE_LISTENING;
    if (report.ptp_detected) { memcpy(report.gm_id, report.btc_id, sizeof(report.gm_id)); report.gm_valid = true; }
    report.master_valid = report.announce_valid = report.observed_best = false;
    report.delay_valid = report.ptp_detected;
    report.ptp_time_valid = report.local_ptp_time_ns != 0;
    strlcpy(report.timestamp_mode, report.hw_clock_backend ? "hardware" : "software", sizeof(report.timestamp_mode));
    publish_report(&report);
}

static void ptp_probe_task(void *arg)
{
    for (;;) {
        xSemaphoreTake(s_trigger, portMAX_DELAY);
        run_probe();
    }
}

static void connect_event_handler(connect_event_t event, void *ctx)
{
    if (event == CONNECT_EVENT_GOT_IP && !s_ran) {
        s_ran = true;
        xSemaphoreGive(s_trigger);
    }
}

// Manual re-run trigger, independent of s_ran -- diag_cmd_run("ptp")
// works whether or not the automatic first-GOT_IP run already fired.
// No IP-readiness check here: if you trigger this before GOT_IP has
// ever happened, ptpd_start() will just find nothing to bind to --
// same failure mode ptpd_start() itself would report either way.
static void cmd_trigger(void *ctx)
{
    xSemaphoreGive(s_trigger);
}

esp_err_t ptp_probe_start(bool use_software_clock)
{
#if CONFIG_IDF_TARGET_ESP32P4 || CONFIG_IDF_TARGET_ESP32C6
    s_use_sw_clock = use_software_clock;
    s_trigger = xSemaphoreCreateBinary();
    if (!s_trigger) return ESP_ERR_NO_MEM;

    xTaskCreate(ptp_probe_task, "ptp_probe", 4096, NULL, 5, NULL);
    connect_register_event_cb(connect_event_handler, NULL);
    diag_cmd_register("ptp", "Run the PTP presence/debug probe", cmd_trigger, NULL);
    return ESP_OK;
#else
    return ESP_OK;
#endif
}
