#include <errno.h>
#include <inttypes.h>
#include <string.h>
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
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
static TaskHandle_t s_workers[2];
static netdiag_family_t s_reports[2];
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static netdiag_report_cb_t s_callback;
static void *s_callback_ctx;

esp_err_t netdiag_register_report_cb(netdiag_report_cb_t cb, void *ctx)
{
    if (!cb) return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&s_lock);
    bool available = !s_callback;
    if (available) {
        s_callback = cb;
        s_callback_ctx = ctx;
    }
    portEXIT_CRITICAL(&s_lock);
    return available ? ESP_OK : ESP_ERR_INVALID_STATE;
}

static void notify_change(void)
{
    portENTER_CRITICAL(&s_lock);
    netdiag_report_cb_t cb = s_callback;
    void *ctx = s_callback_ctx;
    portEXIT_CRITICAL(&s_lock);
    if (cb) cb(ctx);
}

static uint32_t address_id(bool ipv6)
{
    connect_context_t context = connect_snapshot(NULL, NULL);
    return ipv6 ? context.ipv6_id : context.ipv4_id;
}

void netdiag_copy_family(bool ipv6, netdiag_family_t *out)
{
    portENTER_CRITICAL(&s_lock);
    *out = s_reports[ipv6];
    portEXIT_CRITICAL(&s_lock);
    uint32_t current = address_id(ipv6);
    if (!current || out->address_id != current) {
        *out = (netdiag_family_t){
            .address_id = current,
            .state = current ? NETDIAG_FAMILY_PENDING : NETDIAG_FAMILY_NOT_APPLICABLE,
        };
    }
}

// SDK callbacks must not wait for HTTP, DNS or the worker to return.
void netdiag_ping_finished(ping_key_t key, const netdiag_ping_result_t *result)
{
    netdiag_family_t *shared = &s_reports[key.ipv6];
    portENTER_CRITICAL(&s_lock);
    bool current = shared->run_id == key.run_id && shared->state == NETDIAG_FAMILY_PENDING &&
                   shared->ping[key.slot].status == TEST_RUNNING;
    if (current) shared->ping[key.slot] = *result;
    portEXIT_CRITICAL(&s_lock);
    if (current) notify_change();
}

// One worker per family. Preserve any pings published while it was blocked.
static bool publish(bool ipv6, netdiag_family_t *pass)
{
    if (pass->address_id != address_id(ipv6)) return false;
    netdiag_family_t *shared = &s_reports[ipv6];
    portENTER_CRITICAL(&s_lock);
    if (shared->run_id == pass->run_id && shared->address_id == pass->address_id) {
        for (int i = 0; i < PING_COUNT; ++i) {
            if (pass->ping[i].status == TEST_RUNNING && shared->ping[i].status != TEST_WAITING)
                pass->ping[i] = shared->ping[i];
        }
    }
    *shared = *pass;
    portEXIT_CRITICAL(&s_lock);
    notify_change();
    return true;
}

static ping_session_t *launch_ping(bool ipv6, netdiag_family_t *pass, unsigned slot, const char *host,
                                   uint8_t scope)
{
    if (!host || !*host) {
        pass->ping[slot].status = TEST_NO_GATEWAY;
        return NULL;
    }
    pass->ping[slot].status = TEST_RUNNING;
    if (!publish(ipv6, pass)) return NULL;
    ping_key_t key = {.run_id = pass->run_id, .ipv6 = ipv6, .slot = slot};
    netdiag_status_t failure;
    ping_session_t *session = ping_start(host, key, scope, &failure);
    if (!session) pass->ping[slot].status = failure;
    return session;
}

static void log_family(bool ipv6, const netdiag_family_t *report)
{
    ESP_LOGI(TAG, "IPv%d pass %" PRIu32 " complete (started at %" PRId64 " ms)", ipv6 ? 6 : 4, report->run_id,
             report->started_ms);
    if (!ipv6)
        ESP_LOGI(TAG, "Captive portal: %s",
                 report->captive_portal == NETDIAG_CAPTIVE_DETECTED       ? "detected"
                 : report->captive_portal == NETDIAG_CAPTIVE_NOT_DETECTED ? "not detected"
                                                                          : "unknown");
    const char *labels[] = {"gateway", ipv6 ? report->targets.ping_ipv6 : report->targets.ping_ipv4,
                            report->targets.dns_tcp_host};
    for (unsigned i = 0; i < PING_COUNT; ++i) {
        const netdiag_ping_result_t *p = &report->ping[i];
        if (p->status != TEST_DONE) continue;
        ESP_LOGI(TAG,
                 "%s: %" PRIu32 "/%" PRIu32
                 " replies, loss %.1f%%, RTT min/avg/max/jitter %.1f/%.1f/%.1f/%.1f ms",
                 labels[i], p->received, p->sent, p->loss_pct, p->rtt_min_ms, p->rtt_avg_ms, p->rtt_max_ms,
                 p->jitter_ms);
    }
    if (report->tcp.status == TEST_DONE)
        ESP_LOGI(TAG, "TCP %s:80 %s (%.1f ms)", report->targets.dns_tcp_host, report->tcp.ok ? "OK" : "FAILED",
                 report->tcp.connect_ms);
    if (report->stun.status == TEST_DONE)
        ESP_LOGI(TAG, "STUN: %" PRIu32 "/%" PRIu32 " replies, loss %.1f%%, out of order %.1f%%",
                 report->stun.received, report->stun.sent, report->stun.loss_pct, report->stun.ooo_pct);
    if (report->external.status == TEST_DONE || report->external.status == TEST_IO)
        ESP_LOGI(TAG, "External IPv%d: %s", ipv6 ? 6 : 4,
                 report->external.status == TEST_IO ? "(failed)"
                 : ipv6                             ? report->external.ipv6
                                                    : report->external.ipv4);
    if (report->pmtud.ran) ESP_LOGI(TAG, "Path MTU %u, error %d", report->pmtud.pmtu, report->pmtud.error);
}

static void run_family(bool ipv6, uint32_t *sequence)
{
    connect_ipv6_detail_t detail;
    connect_context_t context = connect_snapshot(NULL, &detail);
    uint32_t id = ipv6 ? context.ipv6_id : context.ipv4_id;
    if (!id) return;
    char gateway[INET_ADDRSTRLEN] = {0};
    if (!ipv6) {
        esp_netif_t *netif = esp_netif_get_handle_from_ifkey("ETH_DEF");
        esp_netif_ip_info_t info;
        if (!netif || esp_netif_get_ip_info(netif, &info) != ESP_OK || !info.ip.addr) return;
        if (info.gw.addr) inet_ntop(AF_INET, &info.gw.addr, gateway, sizeof(gateway));
    }
    if (++*sequence == 0) ++*sequence;
    netdiag_family_t pass = {
        .state = NETDIAG_FAMILY_PENDING,
        .address_id = id,
        .run_id = *sequence,
        .started_ms = esp_timer_get_time() / 1000,
    };
    netdiag_copy_targets(&pass.targets);
    ping_session_t *sessions[PING_COUNT] = {0};
    const char *router = ipv6 ? (detail.ra_router_valid ? detail.ra_router : NULL) : gateway;
    sessions[PING_GATEWAY] =
        launch_ping(ipv6, &pass, PING_GATEWAY, router, ipv6 ? detail.ra_router_scope_id : 0);
    if (!ipv6) {
        pass.portal_status = TEST_RUNNING;
        if (!publish(ipv6, &pass)) goto collect;
        pass.captive_portal = netdiag_detect_captive_portal();
        pass.portal_status = TEST_DONE;
        if (pass.captive_portal == NETDIAG_CAPTIVE_DETECTED) {
            pass.ping[PING_DIRECT].status = pass.ping[PING_HOST].status = TEST_CAPTIVE;
            pass.tcp.status = pass.stun.status = pass.external.status = pass.pmtud.status = TEST_CAPTIVE;
            publish(ipv6, &pass);
            goto collect;
        }
    }
    const char *direct = ipv6 ? pass.targets.ping_ipv6 : pass.targets.ping_ipv4;
    sessions[PING_DIRECT] = launch_ping(ipv6, &pass, PING_DIRECT, direct, 0);
    sessions[PING_HOST] = launch_ping(ipv6, &pass, PING_HOST, pass.targets.dns_tcp_host, 0);
    pass.tcp.status = TEST_RUNNING;
    if (!publish(ipv6, &pass)) goto collect;
    tcp_connect_test(pass.targets.dns_tcp_host, 80, ipv6, &pass.tcp);
    if (!ipv6) {
        pass.stun.status = TEST_RUNNING;
        if (!publish(ipv6, &pass)) goto collect;
        stun_udp_loss_probe(&pass.stun);
        if (pass.stun.status != TEST_DNS) pass.stun.status = pass.stun.sent ? TEST_DONE : TEST_SETUP;
    }
    pass.external.status = TEST_RUNNING;
    if (!publish(ipv6, &pass)) goto collect;
    if (ipv6)
        get_ext_ip_ipv6(&pass.external);
    else
        get_ext_ip(&pass.external);
    if (pass.external.status != TEST_DNS)
        pass.external.status = (ipv6 ? pass.external.ipv6_ok : pass.external.ipv4_ok) ? TEST_DONE : TEST_IO;
    pass.pmtud.status = TEST_RUNNING;
    if (!publish(ipv6, &pass)) goto collect;
    if (ipv6)
        pmtud_discover_ipv6(&pass.pmtud);
    else
        pmtud_discover(&pass.pmtud);
    pass.pmtud.status = pass.pmtud.ok ? TEST_DONE : pass.pmtud.error == ETIMEDOUT ? TEST_TIMEOUT : TEST_IO;
    publish(ipv6, &pass);

collect:
    for (int i = 0; i < PING_COUNT; ++i) {
        if (sessions[i]) ping_collect(sessions[i], &pass.ping[i]);
    }
    pass.state = NETDIAG_FAMILY_COMPLETE;
    if (!publish(ipv6, &pass)) return;
    log_family(ipv6, &pass);
}

static void netdiag_task(void *arg)
{
    bool ipv6 = (uintptr_t)arg != 0;
    uint32_t sequence = 0;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        run_family(ipv6, &sequence);
    }
}

static void cmd_trigger(void *ctx)
{
    xTaskNotifyGive(s_workers[0]);
    xTaskNotifyGive(s_workers[1]);
}

static void connect_event_handler(connect_event_t event, void *ctx)
{
    switch (event) {
    case CONNECT_EVENT_GOT_IP:
        cmd_trigger(NULL);
        break;
    case CONNECT_EVENT_GOT_IP6:
        xTaskNotifyGive(s_workers[1]);
        break;
    case CONNECT_EVENT_IP6_LOST:
    case CONNECT_EVENT_IP_LOST:
    case CONNECT_EVENT_LINK_DOWN:
        // connect_snapshot has already invalidated the corresponding IDs.
        notify_change();
        break;
    default:
        break;
    }
}

esp_err_t netdiag_start(void)
{
#if CONFIG_IDF_TARGET_ESP32S3
    esp_err_t load = netdiag_load_targets();
    if (load != ESP_OK) return load;
#endif
    esp_err_t err = ESP_ERR_NO_MEM;
    for (uintptr_t i = 0; i < 2; ++i) {
        if (xTaskCreate(netdiag_task, i ? "netdiag6" : "netdiag4", 8192, (void *)i, 5, &s_workers[i]) !=
            pdPASS)
            goto fail;
    }
    err = diag_cmd_register("netdiag", "Run IPv4 and IPv6 diagnostics", cmd_trigger, NULL);
    if (err != ESP_OK) goto fail;
    err = connect_register_event_cb(connect_event_handler, NULL);
    if (err == ESP_OK) return ESP_OK;
    ESP_ERROR_CHECK_WITHOUT_ABORT(diag_cmd_unregister("netdiag"));
fail:
    for (int i = 0; i < 2; ++i) {
        if (s_workers[i]) vTaskDelete(s_workers[i]);
        s_workers[i] = NULL;
    }
    return err;
}
