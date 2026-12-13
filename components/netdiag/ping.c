#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <netdb.h>
#include "esp_log.h"
#include "lwip/inet.h"
#include "lwip/ip6_addr.h"
#include "ping/ping_sock.h"
#include "ping.h"

static const char *TAG = "netdiag/ping";

/* ============================================================
 * Ping
 * ============================================================ */
typedef struct {
    char label[48];
    double *rtt_samples;
    int sample_count;
    int max_samples;
    netdiag_ping_result_t *out; // NULL if caller doesn't want it recorded
} ping_ctx_t;

static void on_ping_success(esp_ping_handle_t hdl, void *args)
{
    ping_ctx_t *ctx = (ping_ctx_t *)args;
    uint32_t elapsed_time;
    esp_ping_get_profile(hdl, ESP_PING_PROF_TIMEGAP, &elapsed_time, sizeof(elapsed_time));
    if (ctx->sample_count < ctx->max_samples) {
        ctx->rtt_samples[ctx->sample_count++] = elapsed_time;
    }
}

static void on_ping_timeout(esp_ping_handle_t hdl, void *args)
{
    // Loss is derived from ESP_PING_PROF_REQUEST/REPLY in on_ping_end instead
    // of counting timeouts here -- no per-packet action needed.
}

static void on_ping_end(esp_ping_handle_t hdl, void *args)
{
    ping_ctx_t *ctx = (ping_ctx_t *)args;

    uint32_t transmitted, received, total_time_ms;
    esp_ping_get_profile(hdl, ESP_PING_PROF_REQUEST, &transmitted, sizeof(transmitted));
    esp_ping_get_profile(hdl, ESP_PING_PROF_REPLY, &received, sizeof(received));
    esp_ping_get_profile(hdl, ESP_PING_PROF_DURATION, &total_time_ms, sizeof(total_time_ms));

    double loss_pct = transmitted ? ((double)(transmitted - received) * 100.0 / transmitted) : 0.0;

    double rtt_min = 0, rtt_max = 0, rtt_avg = 0, jitter = 0;
    if (ctx->sample_count) {
        double sum = 0;
        rtt_min = rtt_max = ctx->rtt_samples[0];
        for (int i = 0; i < ctx->sample_count; i++) {
            double v = ctx->rtt_samples[i];
            sum += v;
            if (v < rtt_min) rtt_min = v;
            if (v > rtt_max) rtt_max = v;
        }
        rtt_avg = sum / ctx->sample_count;
        double var_sum = 0;
        for (int i = 0; i < ctx->sample_count; i++) {
            double d = ctx->rtt_samples[i] - rtt_avg;
            var_sum += d * d;
        }
        jitter = sqrt(var_sum / ctx->sample_count);
    }

    ESP_LOGI(TAG, "Ping %s: sent=%" PRIu32 " received=%" PRIu32 " loss=%.2f%% time=%" PRIu32 "ms",
             ctx->label, transmitted, received, loss_pct, total_time_ms);
    if (ctx->sample_count) {
        ESP_LOGI(TAG, "Ping %s RTT: min=%.1fms avg=%.1fms max=%.1fms jitter(stddev)=%.1fms",
                 ctx->label, rtt_min, rtt_avg, rtt_max, jitter);
    } else {
        ESP_LOGW(TAG, "Ping %s: no replies received", ctx->label);
    }

    if (ctx->out) {
        *ctx->out = (netdiag_ping_result_t){
            .ran = true,
            .sent = transmitted,
            .received = received,
            .loss_pct = (float)loss_pct,
            .rtt_min_ms = (float)rtt_min,
            .rtt_avg_ms = (float)rtt_avg,
            .rtt_max_ms = (float)rtt_max,
            .jitter_ms = (float)jitter,
        };
    }

    free(ctx->rtt_samples);
    free(ctx);
    esp_ping_delete_session(hdl); // wasn't cleaned up before -- sessions would've leaked
}

static void ping_target(const char *label, ip_addr_t target, netdiag_ping_result_t *out)
{
    ESP_LOGI(TAG, "Pinging %s...", label);
    esp_ping_config_t cfg = ESP_PING_DEFAULT_CONFIG();
    cfg.target_addr = target;
    cfg.count = 3;
    cfg.interval_ms = 10;

    ping_ctx_t *ctx = calloc(1, sizeof(ping_ctx_t));
    if (!ctx) {
        if (out) out->ran = true;
        ESP_LOGE(TAG, "Unable to allocate ping context for %s", label);
        return;
    }
    strlcpy(ctx->label, label, sizeof(ctx->label));
    ctx->max_samples = cfg.count;
    ctx->rtt_samples = calloc(cfg.count, sizeof(double));
    if (!ctx->rtt_samples) {
        free(ctx);
        if (out) out->ran = true;
        return;
    }
    ctx->out = out;

    esp_ping_callbacks_t cbs = {
        .cb_args = ctx,
        .on_ping_success = on_ping_success,
        .on_ping_timeout = on_ping_timeout,
        .on_ping_end = on_ping_end,
    };
    esp_ping_handle_t ping;
    esp_err_t err = esp_ping_new_session(&cfg, &cbs, &ping);
    bool session_created = (err == ESP_OK);
    if (session_created) err = esp_ping_start(ping);
    if (err != ESP_OK) {
        if (session_created) esp_ping_delete_session(ping);
        free(ctx->rtt_samples);
        free(ctx);
        if (out) out->ran = true;
        ESP_LOGE(TAG, "Unable to start ping session for %s: %s", label, esp_err_to_name(err));
    }
}

void ping_host(const char *host, netdiag_ping_result_t *out)
{
    if (out) *out = (netdiag_ping_result_t){ .ran = true };
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_RAW };
    struct addrinfo *res;
    if (getaddrinfo(host, NULL, &hints, &res) != 0) {
        ESP_LOGE(TAG, "DNS resolve failed for %s", host);
        if (out) out->ran = true;
        return;
    }
    ip_addr_t target;
    struct in_addr addr4 = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
    inet_addr_to_ip4addr(ip_2_ip4(&target), &addr4);
    target.type = IPADDR_TYPE_V4;
    freeaddrinfo(res);

    ping_target(host, target, out);
}

void ping_host_ipv6_scoped(const char *host, uint8_t scope_id, netdiag_ping_result_t *out)
{
    if (out) *out = (netdiag_ping_result_t){ .ran = true };
    struct addrinfo hints = { .ai_family = AF_INET6, .ai_socktype = SOCK_RAW };
    struct addrinfo *res;
    if (getaddrinfo(host, NULL, &hints, &res) != 0) {
        ESP_LOGE(TAG, "IPv6 DNS resolve failed for %s", host);
        if (out) out->ran = true;
        return;
    }
    ip_addr_t target = {0};
    const struct sockaddr_in6 *addr6 = (const struct sockaddr_in6 *)res->ai_addr;
    memcpy(ip_2_ip6(&target), &addr6->sin6_addr, sizeof(addr6->sin6_addr));
    ip6_addr_set_zone(ip_2_ip6(&target), scope_id);
    target.type = IPADDR_TYPE_V6;
    freeaddrinfo(res);
    ping_target(host, target, out);
}

void ping_host_ipv6(const char *host, netdiag_ping_result_t *out)
{
    ping_host_ipv6_scoped(host, 0, out);
}
