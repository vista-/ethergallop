#include <sys/socket.h>
#include <netdb.h>
#include <string.h>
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
static uint32_t s_ipv6_generation;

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
    log_ping("gateway-v6", &r->ping_gw_v6);
    log_ping("1.1.1.1-v6", &r->ping_1111_v6);
    log_ping("google.com-v6", &r->ping_google_v6);
    if (r->tcp_google_80.ran) {
        ESP_LOGI(TAG, "  tcp google.com:%u %s (%.1fms)", r->tcp_google_80.port,
                 r->tcp_google_80.ok ? "OK" : "FAILED", r->tcp_google_80.connect_ms);
    }
    if (r->tcp_google_80_v6.ran) {
        ESP_LOGI(TAG, "  IPv6 tcp google.com:%u %s (%.1fms)", r->tcp_google_80_v6.port,
                 r->tcp_google_80_v6.ok ? "OK" : "FAILED", r->tcp_google_80_v6.connect_ms);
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
    if (r->ext_ip_v6.ran) {
        ESP_LOGI(TAG, "  ext IPv6: %s", r->ext_ip_v6.ipv6_ok ? r->ext_ip_v6.ipv6 : "(failed)");
    }
    if (r->pmtud_v6.ran) {
        if (r->pmtud_v6.ok) ESP_LOGI(TAG, "  pmtud IPv6 to 2606:4700:4700::1111: path MTU=%u bytes", r->pmtud_v6.pmtu);
        else ESP_LOGW(TAG, "  pmtud IPv6 to 2606:4700:4700::1111: FAILED (error %d)", r->pmtud_v6.error);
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

static void publish_ipv6_report(const netdiag_report_t *report, uint32_t generation)
{
    netdiag_report_cb_t cb;
    void *ctx;
    portENTER_CRITICAL(&s_report_mux);
    if (generation != s_ipv6_generation) {
        portEXIT_CRITICAL(&s_report_mux);
        return;
    }
    s_report = *report;
    s_has_report = true;
    cb = s_report_cb;
    ctx = s_report_cb_ctx;
    portEXIT_CRITICAL(&s_report_mux);
    if (cb) cb(ctx);
}

static void publish_v4_report(netdiag_report_t *report, uint32_t generation)
{
    netdiag_report_cb_t cb;
    void *ctx;
    portENTER_CRITICAL(&s_report_mux);
    if (generation != s_ipv6_generation) {
        memset(&report->ping_gw_v6, 0, sizeof(report->ping_gw_v6));
        memset(&report->ping_1111_v6, 0, sizeof(report->ping_1111_v6));
        memset(&report->ping_google_v6, 0, sizeof(report->ping_google_v6));
        memset(&report->tcp_google_80_v6, 0, sizeof(report->tcp_google_80_v6));
        memset(&report->ext_ip_v6, 0, sizeof(report->ext_ip_v6));
        memset(&report->pmtud_v6, 0, sizeof(report->pmtud_v6));
    }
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
    uint32_t generation;
    portENTER_CRITICAL(&s_report_mux);
    generation = s_ipv6_generation;
    portEXIT_CRITICAL(&s_report_mux);
    netdiag_report_t report = { .uptime_s = (uint32_t)(esp_timer_get_time() / 1000000) };
    netdiag_report_t previous;
    if (netdiag_copy_report(&previous)) {
        report.ping_gw_v6 = previous.ping_gw_v6;
        report.ping_1111_v6 = previous.ping_1111_v6;
        report.ping_google_v6 = previous.ping_google_v6;
        report.tcp_google_80_v6 = previous.tcp_google_80_v6;
        report.ext_ip_v6 = previous.ext_ip_v6;
        report.pmtud_v6 = previous.pmtud_v6;
    }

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
        connect_ipv6_detail_t detail = {0};
        connect_copy_ipv6_detail(&detail);
        if (!detail.global_valid) {
            memset(&report.ping_gw_v6, 0, sizeof(report.ping_gw_v6));
            memset(&report.ping_1111_v6, 0, sizeof(report.ping_1111_v6));
            memset(&report.ping_google_v6, 0, sizeof(report.ping_google_v6));
            memset(&report.tcp_google_80_v6, 0, sizeof(report.tcp_google_80_v6));
            memset(&report.ext_ip_v6, 0, sizeof(report.ext_ip_v6));
            memset(&report.pmtud_v6, 0, sizeof(report.pmtud_v6));
        }
        ESP_LOGW(TAG, "Captive portal detected -- stopping diagnostic pass");
        publish_v4_report(&report, generation);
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

    connect_ipv6_detail_t detail = {0};
    connect_copy_ipv6_detail(&detail);
    if (!detail.global_valid) {
        memset(&report.ping_gw_v6, 0, sizeof(report.ping_gw_v6));
        memset(&report.ping_1111_v6, 0, sizeof(report.ping_1111_v6));
        memset(&report.ping_google_v6, 0, sizeof(report.ping_google_v6));
        memset(&report.tcp_google_80_v6, 0, sizeof(report.tcp_google_80_v6));
        memset(&report.ext_ip_v6, 0, sizeof(report.ext_ip_v6));
        memset(&report.pmtud_v6, 0, sizeof(report.pmtud_v6));
    }

    publish_v4_report(&report, generation);
    netdiag_log_report(&report);
}

static void netdiag_clear_ipv6(void);

static void netdiag_run_ipv6(void)
{
    uint32_t generation;
    portENTER_CRITICAL(&s_report_mux);
    generation = s_ipv6_generation;
    portEXIT_CRITICAL(&s_report_mux);
    connect_ipv6_detail_t detail = {0};
    connect_copy_ipv6_detail(&detail);
    if (!detail.global_valid) { netdiag_clear_ipv6(); return; }
    netdiag_report_t report = {0};
    (void)netdiag_copy_report(&report);
    report.uptime_s = (uint32_t)(esp_timer_get_time() / 1000000);

    if (detail.ra_router_valid && detail.ra_router[0])
        ping_host_ipv6_scoped(detail.ra_router, detail.ra_router_scope_id, &report.ping_gw_v6);
    ping_host_ipv6("2606:4700:4700::1111", &report.ping_1111_v6);
    ping_host_ipv6("google.com", &report.ping_google_v6);
    tcp_connect_test_ipv6("google.com", 80, &report.tcp_google_80_v6);
    get_ext_ip_ipv6(&report.ext_ip_v6);
    pmtud_discover_ipv6(&report.pmtud_v6);
    connect_copy_ipv6_detail(&detail);
    if (!detail.global_valid) { netdiag_clear_ipv6(); return; }
    publish_ipv6_report(&report, generation);
    netdiag_log_report(&report);
}

static void netdiag_clear_ipv6(void)
{
    netdiag_report_cb_t cb;
    void *ctx;
    portENTER_CRITICAL(&s_report_mux);
    ++s_ipv6_generation;
    memset(&s_report.ping_gw_v6, 0, sizeof(s_report.ping_gw_v6));
    memset(&s_report.ping_1111_v6, 0, sizeof(s_report.ping_1111_v6));
    memset(&s_report.ping_google_v6, 0, sizeof(s_report.ping_google_v6));
    memset(&s_report.tcp_google_80_v6, 0, sizeof(s_report.tcp_google_80_v6));
    memset(&s_report.ext_ip_v6, 0, sizeof(s_report.ext_ip_v6));
    memset(&s_report.pmtud_v6, 0, sizeof(s_report.pmtud_v6));
    cb = s_has_report ? s_report_cb : NULL;
    ctx = s_report_cb_ctx;
    portEXIT_CRITICAL(&s_report_mux);
    if (cb) cb(ctx);
}

/* ============================================================
 * Event-driven trigger
 * ============================================================ */
static SemaphoreHandle_t s_trigger;
static portMUX_TYPE s_trigger_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_pending_triggers;
enum { TRIGGER_V4 = 1U, TRIGGER_V6 = 2U, TRIGGER_V6_LOST = 4U };

static void queue_trigger(uint32_t trigger)
{
    portENTER_CRITICAL(&s_trigger_mux);
    s_pending_triggers |= trigger;
    portEXIT_CRITICAL(&s_trigger_mux);
    xSemaphoreGive(s_trigger);
}

static void connect_event_handler(connect_event_t event, void *ctx)
{
    switch (event) {
        case CONNECT_EVENT_GOT_IP:
            queue_trigger(TRIGGER_V4);
            break;
        case CONNECT_EVENT_GOT_IP6:
            queue_trigger(TRIGGER_V6);
            break;
        case CONNECT_EVENT_IP6_LOST:
            netdiag_clear_ipv6();
            queue_trigger(TRIGGER_V6_LOST);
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
        portENTER_CRITICAL(&s_trigger_mux);
        uint32_t triggers = s_pending_triggers;
        s_pending_triggers = 0;
        portEXIT_CRITICAL(&s_trigger_mux);
        if (triggers & TRIGGER_V6_LOST) netdiag_clear_ipv6();
        if (triggers & TRIGGER_V4) {
            ESP_LOGI(TAG, "IPv4 acquired -- running diagnostic pass");
            netdiag_run_once();
        }
        if (triggers & TRIGGER_V6) {
            ESP_LOGI(TAG, "IPv6 acquired -- running IPv6 diagnostic pass");
            netdiag_run_ipv6();
        } else if (triggers & TRIGGER_V4) {
            connect_ipv6_detail_t detail = {0};
            connect_copy_ipv6_detail(&detail);
            if (detail.global_valid) netdiag_run_ipv6();
        }
    }
}

/* ============================================================
 * Public API
 * ============================================================ */
static void cmd_trigger(void *ctx)
{
    queue_trigger(TRIGGER_V4 | TRIGGER_V6);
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
