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
static netdiag_report_t s_report = {
    .ipv4_state = NETDIAG_FAMILY_NOT_APPLICABLE,
    .ipv6_state = NETDIAG_FAMILY_NOT_APPLICABLE,
};
static bool s_has_report;
static portMUX_TYPE s_report_mux = portMUX_INITIALIZER_UNLOCKED;
static netdiag_report_cb_t s_report_cb;
static void *s_report_cb_ctx;
static uint32_t s_ipv4_generation;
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
        ESP_LOGI(TAG, "  ext IPv4: %s", r->ext_ip.ipv4_ok ? r->ext_ip.ipv4 : "(failed)");
    }
    if (r->pmtud.ran) {
        if (r->pmtud.ok) {
            ESP_LOGI(TAG, "  pmtud to 1.1.1.1: path MTU=%u bytes", r->pmtud.pmtu);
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

static void publish_ipv6_report(netdiag_report_t *report, uint32_t ipv4_generation,
                                uint32_t ipv6_generation)
{
    netdiag_report_cb_t cb;
    void *ctx;
    portENTER_CRITICAL(&s_report_mux);
    if (ipv6_generation != s_ipv6_generation) {
        portEXIT_CRITICAL(&s_report_mux);
        return;
    }
    if (ipv4_generation != s_ipv4_generation) {
        report->ipv4_state = s_report.ipv4_state;
        report->captive_portal = s_report.captive_portal;
        report->ping_gw = s_report.ping_gw;
        report->ping_1111 = s_report.ping_1111;
        report->ping_google = s_report.ping_google;
        report->tcp_google_80 = s_report.tcp_google_80;
        report->stun = s_report.stun;
        report->ext_ip = s_report.ext_ip;
        report->pmtud = s_report.pmtud;
    }
    s_report = *report;
    s_has_report = true;
    cb = s_report_cb;
    ctx = s_report_cb_ctx;
    portEXIT_CRITICAL(&s_report_mux);
    if (cb) cb(ctx);
}

static void publish_v4_report(netdiag_report_t *report, uint32_t ipv4_generation,
                              uint32_t ipv6_generation)
{
    netdiag_report_cb_t cb;
    void *ctx;
    portENTER_CRITICAL(&s_report_mux);
    if (ipv4_generation != s_ipv4_generation) {
        portEXIT_CRITICAL(&s_report_mux);
        return;
    }
    if (ipv6_generation != s_ipv6_generation) {
        memset(&report->ping_gw_v6, 0, sizeof(report->ping_gw_v6));
        memset(&report->ping_1111_v6, 0, sizeof(report->ping_1111_v6));
        memset(&report->ping_google_v6, 0, sizeof(report->ping_google_v6));
        memset(&report->tcp_google_80_v6, 0, sizeof(report->tcp_google_80_v6));
        memset(&report->ext_ip_v6, 0, sizeof(report->ext_ip_v6));
        memset(&report->pmtud_v6, 0, sizeof(report->pmtud_v6));
        report->ipv6_state = NETDIAG_FAMILY_NOT_APPLICABLE;
    }
    s_report = *report;
    s_has_report = true;
    cb = s_report_cb;
    ctx = s_report_cb_ctx;
    portEXIT_CRITICAL(&s_report_mux);
    if (cb) cb(ctx);
}

static bool netdiag_has_ipv4(void)
{
    bool link_up = false;
    bool have_ip = false;
    connect_copy_report_state(&link_up, &have_ip, NULL);
    if (!link_up || !have_ip) return false;
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("ETH_DEF");
    esp_netif_ip_info_t ip_info;
    return netif && esp_netif_get_ip_info(netif, &ip_info) == ESP_OK && ip_info.ip.addr != 0;
}

static bool netdiag_has_global_ipv6(void)
{
    connect_ipv6_detail_t detail = {0};
    connect_copy_ipv6_detail(&detail);
    return detail.global_valid;
}

static void clear_ipv4_results(netdiag_report_t *report)
{
    report->captive_portal = NETDIAG_CAPTIVE_UNKNOWN;
    memset(&report->ping_gw, 0, sizeof(report->ping_gw));
    memset(&report->ping_1111, 0, sizeof(report->ping_1111));
    memset(&report->ping_google, 0, sizeof(report->ping_google));
    memset(&report->tcp_google_80, 0, sizeof(report->tcp_google_80));
    memset(&report->stun, 0, sizeof(report->stun));
    memset(&report->ext_ip, 0, sizeof(report->ext_ip));
    memset(&report->pmtud, 0, sizeof(report->pmtud));
}

/* ============================================================
 * The actual test sequence -- unchanged from before, just renamed
 * and made internal now that it's triggered by events instead of
 * called directly. Each sub-test fills its report slot; the pass
 * publishes the report when it finishes or captive detection stops it.
 * ============================================================ */
static void netdiag_run_once(void)
{
    uint32_t ipv4_generation;
    uint32_t ipv6_generation;
    portENTER_CRITICAL(&s_report_mux);
    ipv4_generation = s_ipv4_generation;
    ipv6_generation = s_ipv6_generation;
    portEXIT_CRITICAL(&s_report_mux);
    bool has_ipv4 = netdiag_has_ipv4();
    bool has_ipv6 = netdiag_has_global_ipv6();
    netdiag_report_t report = {0};
    bool has_report = netdiag_copy_report(&report);
    clear_ipv4_results(&report);
    report.uptime_s = (uint32_t)(esp_timer_get_time() / 1000000);
    report.ipv4_state = has_ipv4 ? NETDIAG_FAMILY_PENDING : NETDIAG_FAMILY_NOT_APPLICABLE;
    if (!has_ipv6 || !has_report || report.ipv6_state != NETDIAG_FAMILY_COMPLETE) {
        memset(&report.ping_gw_v6, 0, sizeof(report.ping_gw_v6));
        memset(&report.ping_1111_v6, 0, sizeof(report.ping_1111_v6));
        memset(&report.ping_google_v6, 0, sizeof(report.ping_google_v6));
        memset(&report.tcp_google_80_v6, 0, sizeof(report.tcp_google_80_v6));
        memset(&report.ext_ip_v6, 0, sizeof(report.ext_ip_v6));
        memset(&report.pmtud_v6, 0, sizeof(report.pmtud_v6));
        report.ipv6_state = has_ipv6 ? NETDIAG_FAMILY_PENDING : NETDIAG_FAMILY_NOT_APPLICABLE;
    }
    publish_v4_report(&report, ipv4_generation, ipv6_generation);
    if (!has_ipv4) {
        ESP_LOGI(TAG, "No IPv4 address available -- skipping IPv4 diagnostics");
        return;
    }

    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("ETH_DEF");
    esp_netif_ip_info_t ip_info;
    ping_session_t *gateway = NULL;
    if (netif && esp_netif_get_ip_info(netif, &ip_info) == ESP_OK && ip_info.gw.addr != 0) {
        ip_addr_t gw = IPADDR4_INIT(ip_info.gw.addr);
        char gw_str[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &(gw), gw_str, INET_ADDRSTRLEN);
        gateway = ping_start(gw_str, false, 0);
    } else {
        ESP_LOGW(TAG, "No gateway address available -- skipping gateway ping");
    }

    report.captive_portal = netdiag_detect_captive_portal();
    if (gateway) ping_collect(gateway, &report.ping_gw);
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
            report.ipv6_state = NETDIAG_FAMILY_NOT_APPLICABLE;
        }
        ESP_LOGW(TAG, "Captive portal detected -- stopping diagnostic pass");
        report.ipv4_state = NETDIAG_FAMILY_COMPLETE;
        publish_v4_report(&report, ipv4_generation, ipv6_generation);
        netdiag_log_report(&report);
        return;
    }

    ping_session_t *cloudflare = ping_start("1.1.1.1", false, 0);
    ping_session_t *google = ping_start("google.com", false, 0);
    ping_collect(cloudflare, &report.ping_1111);
    ping_collect(google, &report.ping_google);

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
        report.ipv6_state = NETDIAG_FAMILY_NOT_APPLICABLE;
    }

    report.ipv4_state = NETDIAG_FAMILY_COMPLETE;
    publish_v4_report(&report, ipv4_generation, ipv6_generation);
    netdiag_log_report(&report);
}

static void netdiag_clear_ipv6(void);

static void netdiag_run_ipv6(void)
{
    uint32_t ipv4_generation;
    uint32_t ipv6_generation;
    portENTER_CRITICAL(&s_report_mux);
    ipv4_generation = s_ipv4_generation;
    ipv6_generation = s_ipv6_generation;
    portEXIT_CRITICAL(&s_report_mux);
    connect_ipv6_detail_t detail = {0};
    connect_copy_ipv6_detail(&detail);
    if (!detail.global_valid) { netdiag_clear_ipv6(); return; }
    netdiag_report_t report = {0};
    bool has_report = netdiag_copy_report(&report);
    report.uptime_s = (uint32_t)(esp_timer_get_time() / 1000000);
    if (!has_report)
        report.ipv4_state = netdiag_has_ipv4() ? NETDIAG_FAMILY_PENDING : NETDIAG_FAMILY_NOT_APPLICABLE;
    report.ipv6_state = NETDIAG_FAMILY_PENDING;
    memset(&report.ping_gw_v6, 0, sizeof(report.ping_gw_v6));
    memset(&report.ping_1111_v6, 0, sizeof(report.ping_1111_v6));
    memset(&report.ping_google_v6, 0, sizeof(report.ping_google_v6));
    memset(&report.tcp_google_80_v6, 0, sizeof(report.tcp_google_80_v6));
    memset(&report.ext_ip_v6, 0, sizeof(report.ext_ip_v6));
    memset(&report.pmtud_v6, 0, sizeof(report.pmtud_v6));
    publish_ipv6_report(&report, ipv4_generation, ipv6_generation);

    ping_session_t *gateway = NULL;
    if (detail.ra_router_valid && detail.ra_router[0])
        gateway = ping_start(detail.ra_router, true, detail.ra_router_scope_id);
    ping_session_t *cloudflare = ping_start("2606:4700:4700::1111", true, 0);
    ping_session_t *google = ping_start("google.com", true, 0);
    tcp_connect_test_ipv6("google.com", 80, &report.tcp_google_80_v6);
    get_ext_ip_ipv6(&report.ext_ip_v6);
    pmtud_discover_ipv6(&report.pmtud_v6);
    if (gateway) ping_collect(gateway, &report.ping_gw_v6);
    ping_collect(cloudflare, &report.ping_1111_v6);
    ping_collect(google, &report.ping_google_v6);
    connect_copy_ipv6_detail(&detail);
    if (!detail.global_valid) { netdiag_clear_ipv6(); return; }
    report.ipv6_state = NETDIAG_FAMILY_COMPLETE;
    publish_ipv6_report(&report, ipv4_generation, ipv6_generation);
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
    s_report.ipv6_state = NETDIAG_FAMILY_NOT_APPLICABLE;
    cb = s_has_report ? s_report_cb : NULL;
    ctx = s_report_cb_ctx;
    portEXIT_CRITICAL(&s_report_mux);
    if (cb) cb(ctx);
}

static void netdiag_clear_ipv4(void)
{
    netdiag_report_cb_t cb;
    void *ctx;
    portENTER_CRITICAL(&s_report_mux);
    ++s_ipv4_generation;
    clear_ipv4_results(&s_report);
    s_report.ipv4_state = NETDIAG_FAMILY_NOT_APPLICABLE;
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
        case CONNECT_EVENT_IP_LOST:
            netdiag_clear_ipv4();
            break;
        case CONNECT_EVENT_LINK_UP:
            s_link_up = true;
            break;
        case CONNECT_EVENT_LINK_DOWN:
            s_link_up = false;
            netdiag_clear_ipv4();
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
