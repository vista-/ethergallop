#include <sys/socket.h>
#include <netdb.h>
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include "connect.h"
#include "diag_cmd.h"
#include "netdiag.h"
#include "netdiag_internal.h"
#include "ping.h"
#include "tcp.h"
#include "stun.h"
#include "ext_ip.h"
#include "pmtud.h"

static const char *TAG = "netdiag";

volatile bool s_link_up = false;

// Last completed pass, exposed via netdiag_get_report(). Written only
// by netdiag_task, including when captive detection stops a pass early.
static netdiag_report_t s_report;
static bool s_has_report;
static portMUX_TYPE s_report_mux = portMUX_INITIALIZER_UNLOCKED;
static netdiag_report_cb_t s_report_cb;
static void *s_report_cb_ctx;

static void log_ping(const char *label, const netdiag_ping_result_t *r)
{
    if (!r->ran) return;
    ESP_LOGI(TAG, "  ping %-12s sent=%" PRIu32 " recv=%" PRIu32 " loss=%.1f%% "
                  "rtt(min/avg/max/jitter)=%.1f/%.1f/%.1f/%.1fms",
             label, r->sent, r->received, r->loss_pct,
             r->rtt_min_ms, r->rtt_avg_ms, r->rtt_max_ms, r->jitter_ms);
}

static void netdiag_log_report(const netdiag_report_t *r)
{
    ESP_LOGI(TAG, "=== diagnostic report (uptime %" PRIu32 "s) ===", r->uptime_s);
    ESP_LOGI(TAG, "  captive portal: %s",
             r->captive_portal == NETDIAG_CAPTIVE_DETECTED ? "detected" :
             r->captive_portal == NETDIAG_CAPTIVE_NOT_DETECTED ? "not detected" : "unknown");
    log_ping("gateway", &r->ping_gw);
    log_ping("1.1.1.1", &r->ping_1111);
    log_ping("google.com", &r->ping_google);
    if (r->tcp_google_80.ran) {
        ESP_LOGI(TAG, "  tcp google.com:%u %s (%.1fms)", r->tcp_google_80.port,
                 r->tcp_google_80.ok ? "OK" : "FAILED", r->tcp_google_80.connect_ms);
    }
    if (r->stun.ran) {
        ESP_LOGI(TAG, "  stun sent=%" PRIu32 " recv=%" PRIu32 " loss=%.1f%% ooo=%.1f%% "
                      "rtt(min/avg/max/jitter)=%.1f/%.1f/%.1f/%.1fms",
                 r->stun.sent, r->stun.received, r->stun.loss_pct, r->stun.ooo_pct,
                 r->stun.rtt_min_ms, r->stun.rtt_avg_ms, r->stun.rtt_max_ms, r->stun.jitter_ms);
    }
    if (r->ext_ip.ran) {
        ESP_LOGI(TAG, "  ext ip: v4=%s v6=%s", r->ext_ip.ipv4_ok ? r->ext_ip.ipv4 : "(failed)",
                 r->ext_ip.ipv6_ok ? r->ext_ip.ipv6 : "(failed)");
    }
    if (r->pmtud.ran) {
        if (r->pmtud.ok) {
            ESP_LOGI(TAG, "  pmtud to 1.1.1.1: path MTU=%u bytes (IPv4 packet)", r->pmtud.pmtu);
        } else {
            ESP_LOGW(TAG, "  pmtud to 1.1.1.1: FAILED (error %d)", r->pmtud.error);
        }
    }
    ESP_LOGI(TAG, "=== end report (struct is %u bytes, BLE-ready) ===", (unsigned)sizeof(*r));
}

const netdiag_report_t *netdiag_get_report(void)
{
    return &s_report;
}

bool netdiag_copy_report(netdiag_report_t *report)
{
    if (!report) return false;
    portENTER_CRITICAL(&s_report_mux);
    *report = s_report;
    bool available = s_has_report;
    portEXIT_CRITICAL(&s_report_mux);
    return available;
}

esp_err_t netdiag_register_report_cb(netdiag_report_cb_t cb, void *ctx)
{
    if (!cb) return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&s_report_mux);
    if (s_report_cb) {
        portEXIT_CRITICAL(&s_report_mux);
        return ESP_ERR_INVALID_STATE;
    }
    s_report_cb = cb;
    s_report_cb_ctx = ctx;
    bool has_report = s_has_report;
    portEXIT_CRITICAL(&s_report_mux);
    if (has_report) cb(ctx);
    return ESP_OK;
}

static void publish_report(const netdiag_report_t *report)
{
    netdiag_report_cb_t cb;
    void *ctx;
    portENTER_CRITICAL(&s_report_mux);
    s_report = *report;
    s_has_report = true;
    cb = s_report_cb;
    ctx = s_report_cb_ctx;
    portEXIT_CRITICAL(&s_report_mux);
    if (cb) cb(ctx);
}

/* ============================================================
 * The actual test sequence -- unchanged from before, just renamed
 * and made internal now that it's triggered by events instead of
 * called directly. Each sub-test fills its report slot; the pass
 * publishes the report when it finishes or captive detection stops it.
 * ============================================================ */
static void netdiag_run_once(void)
{
    netdiag_report_t report = { .uptime_s = (uint32_t)(esp_timer_get_time() / 1000000) };

    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("ETH_DEF");
    esp_netif_ip_info_t ip_info;
    if (netif && esp_netif_get_ip_info(netif, &ip_info) == ESP_OK && ip_info.gw.addr != 0) {
        ip_addr_t gw = IPADDR4_INIT(ip_info.gw.addr);
        char gw_str[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &(gw), gw_str, INET_ADDRSTRLEN);
        ping_host(gw_str, &report.ping_gw);
    } else {
        ESP_LOGW(TAG, "No gateway address available -- skipping gateway ping");
    }

    report.captive_portal = netdiag_detect_captive_portal();
    if (report.captive_portal == NETDIAG_CAPTIVE_DETECTED) {
        ESP_LOGW(TAG, "Captive portal detected -- stopping diagnostic pass");
        publish_report(&report);
        netdiag_log_report(&report);
        return;
    }

    ping_host("1.1.1.1", &report.ping_1111);
    ping_host("google.com", &report.ping_google);

    // Give the pings above a moment to finish before opening the TCP test
    vTaskDelay(pdMS_TO_TICKS(3000));

    tcp_connect_test("google.com", 80, &report.tcp_google_80);

    stun_udp_loss_probe(&report.stun);

    get_ext_ip(&report.ext_ip);

    pmtud_discover(&report.pmtud);

    publish_report(&report);
    netdiag_log_report(&report);
}

/* ============================================================
 * Event-driven trigger
 * ============================================================ */
static SemaphoreHandle_t s_trigger;

static void connect_event_handler(connect_event_t event, void *ctx)
{
    switch (event) {
        case CONNECT_EVENT_GOT_IP:
            xSemaphoreGive(s_trigger); // wake netdiag_task for a fresh pass
            break;
        case CONNECT_EVENT_LINK_UP:
            s_link_up = true;
            break;
        case CONNECT_EVENT_LINK_DOWN:
            s_link_up = false;
            // Deliberately no action beyond the flag itself here --
            // ping/TCP sub-tests are already short/bounded and will
            // finish on their own. The STUN loop checks this flag
            // directly (see stun_udp_loss_probe()) since it's the one
            // long-running test where "keep going for minutes after
            // the cable was pulled" is actually worth avoiding.
            break;
        default:
            break;
    }
}

static void netdiag_task(void *arg)
{
    for (;;) {
        xSemaphoreTake(s_trigger, portMAX_DELAY);
        ESP_LOGI(TAG, "IP acquired -- running diagnostic pass");
        netdiag_run_once();
    }
}

/* ============================================================
 * Public API
 * ============================================================ */
static void cmd_trigger(void *ctx)
{
    xSemaphoreGive(s_trigger);
}

esp_err_t netdiag_start(void)
{
    s_trigger = xSemaphoreCreateBinary();
    if (!s_trigger) return ESP_ERR_NO_MEM;

    TaskHandle_t task;
    if (xTaskCreate(netdiag_task, "netdiag", 8192, NULL, 5, &task) != pdPASS) {
        vSemaphoreDelete(s_trigger);
        s_trigger = NULL;
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = diag_cmd_register("netdiag", "Run IP diagnostics (gateway/captive/ping/TCP/STUN/ext-IP/PMTUD)", cmd_trigger, NULL);
    if (err != ESP_OK) {
        vTaskDelete(task);
        vSemaphoreDelete(s_trigger);
        s_trigger = NULL;
        return err;
    }

    err = connect_register_event_cb(connect_event_handler, NULL);
    if (err != ESP_OK) {
        esp_err_t unregister_err = diag_cmd_unregister("netdiag");
        if (unregister_err != ESP_OK) ESP_LOGE(TAG, "Failed to remove netdiag command: %s", esp_err_to_name(unregister_err));
        vTaskDelete(task);
        vSemaphoreDelete(s_trigger);
        s_trigger = NULL;
        return err;
    }
    // If a lease is already held at registration time, the replay in
    // connect_register_event_cb() fires GOT_IP immediately, which
    // gives the semaphore right away and triggers an initial pass.
    return ESP_OK;
}
