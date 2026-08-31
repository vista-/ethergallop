#include <string.h>
#include <math.h>
#include <sys/socket.h>
#include <netdb.h>
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include "ping/ping_sock.h"
#include "netdiag.h"

static const char *TAG = "netdiag";

/* ============================================================
 * Ping
 * ============================================================ */
typedef struct {
    const char *label; // caller must pass a string with static/program lifetime
    double *rtt_samples;
    int sample_count;
    int max_samples;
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

    free(ctx->rtt_samples);
    free(ctx);
    esp_ping_delete_session(hdl); // wasn't cleaned up before -- sessions would've leaked
}

static void ping_target(const char *label, ip_addr_t target)
{
    ESP_LOGI(TAG, "Pinging %s...", label);
    esp_ping_config_t cfg = ESP_PING_DEFAULT_CONFIG();
    cfg.target_addr = target;
    cfg.count = 5;

    ping_ctx_t *ctx = calloc(1, sizeof(ping_ctx_t));
    ctx->label = label;
    ctx->max_samples = cfg.count;
    ctx->rtt_samples = calloc(cfg.count, sizeof(double));

    esp_ping_callbacks_t cbs = {
        .cb_args = ctx,
        .on_ping_success = on_ping_success,
        .on_ping_timeout = on_ping_timeout,
        .on_ping_end = on_ping_end,
    };
    esp_ping_handle_t ping;
    esp_ping_new_session(&cfg, &cbs, &ping);
    esp_ping_start(ping);
}

static void ping_host(const char *host)
{
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_RAW };
    struct addrinfo *res;
    if (getaddrinfo(host, NULL, &hints, &res) != 0) {
        ESP_LOGE(TAG, "DNS resolve failed for %s", host);
        return;
    }
    ip_addr_t target;
    struct in_addr addr4 = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
    inet_addr_to_ip4addr(ip_2_ip4(&target), &addr4);
    target.type = IPADDR_TYPE_V4;
    freeaddrinfo(res);

    ping_target(host, target);
}

/* ============================================================
 * TCP connect
 * ============================================================ */
static void tcp_connect_test(const char *host, int port)
{
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM };
    struct addrinfo *res;
    if (getaddrinfo(host, NULL, &hints, &res) != 0) {
        ESP_LOGE(TAG, "DNS resolve failed for %s", host);
        return;
    }
    ((struct sockaddr_in *)res->ai_addr)->sin_port = htons(port);

    int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    int64_t t0 = esp_timer_get_time();
    int rc = connect(sock, res->ai_addr, res->ai_addrlen);
    int64_t t1 = esp_timer_get_time();
    freeaddrinfo(res);

    if (rc == 0) {
        ESP_LOGI(TAG, "TCP connect to %s:%d OK (%.1f ms)", host, port, (t1 - t0) / 1000.0);
    } else {
        ESP_LOGE(TAG, "TCP connect to %s:%d FAILED: errno %d", host, port, errno);
    }
    close(sock);
}

/* ============================================================
 * STUN UDP loss/RTT probe
 * Adapted from run_udp_like_loss_probe() in
 * https://github.com/kavehtehrani/cloudflare-speed-cli
 * (src/engine/turn_udp.rs) -- same core algorithm: per-probe STUN
 * Binding Request/Response matched by transaction ID (not just
 * send order), so a late reply to an older probe can't get
 * mis-attributed to the current one, plus loss/out-of-order/RTT
 * stats over the whole run. MOS/quality-label scoring from the
 * original wasn't carried over -- not asked for, and it's a VoIP-
 * specific interpretation layered on top of these same stats; easy
 * to add back if wanted.
 * ============================================================ */
#define STUN_HOST "stun.cloudflare.com"
#define STUN_PORT 3478
#define STUN_PROBE_COUNT 1000
#define STUN_PROBE_TIMEOUT_MS 500  // per-probe wait for a matching reply
#define STUN_PROBE_INTERVAL_MS 10  // gap between probes
// Both are illustrative defaults -- the original's exact
// crate::constants::UDP_PROBE_TIMEOUT/INTERVAL values weren't visible
// in the fetched file (defined elsewhere in that repo), so tune these
// for your link rather than trusting them as authoritative.

typedef struct {
    uint8_t txid[12];
    uint32_t seq;
    int64_t send_time_us;
    bool in_use;
} stun_probe_t;

static void build_stun_binding_request(const uint8_t txid[12], uint8_t out[20])
{
    out[0] = 0x00; out[1] = 0x01; // Binding Request
    out[2] = 0x00; out[3] = 0x00; // length = 0 (no attributes)
    out[4] = 0x21; out[5] = 0x12; out[6] = 0xA4; out[7] = 0x42; // magic cookie
    memcpy(out + 8, txid, 12);
}

/* Returns true and fills *out_seq if buf is a STUN Binding Success
 * Response whose transaction ID matches a probe we sent. */
static bool match_binding_response(const uint8_t *buf, int len,
                                    stun_probe_t *probes, uint32_t sent_so_far,
                                    uint32_t *out_seq)
{
    if (len < 20) return false;
    if (buf[0] != 0x01 || buf[1] != 0x01) return false; // not Binding Success Response
    if (buf[4] != 0x21 || buf[5] != 0x12 || buf[6] != 0xA4 || buf[7] != 0x42) return false;

    const uint8_t *rx_txid = buf + 8;
    for (uint32_t i = 0; i < sent_so_far; i++) {
        if (probes[i].in_use && memcmp(probes[i].txid, rx_txid, 12) == 0) {
            *out_seq = probes[i].seq;
            return true;
        }
    }
    return false; // unrelated datagram
}

static void stun_udp_loss_probe(void)
{
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM };
    struct addrinfo *res;
    if (getaddrinfo(STUN_HOST, NULL, &hints, &res) != 0) {
        ESP_LOGE(TAG, "DNS resolve failed for %s", STUN_HOST);
        return;
    }
    ((struct sockaddr_in *)res->ai_addr)->sin_port = htons(STUN_PORT);

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "STUN socket failed: %s", strerror(errno));
        freeaddrinfo(res);
        return;
    }
    if (connect(sock, res->ai_addr, res->ai_addrlen) != 0) {
        ESP_LOGE(TAG, "STUN connect failed: %s", strerror(errno));
        freeaddrinfo(res);
        close(sock);
        return;
    }
    freeaddrinfo(res);

    stun_probe_t *probes = calloc(STUN_PROBE_COUNT, sizeof(stun_probe_t));
    bool *arrived = calloc(STUN_PROBE_COUNT, sizeof(bool));
    double *rtt_samples = calloc(STUN_PROBE_COUNT, sizeof(double));
    if (!probes || !arrived || !rtt_samples) {
        ESP_LOGE(TAG, "STUN probe: allocation failed");
        free(probes); free(arrived); free(rtt_samples);
        close(sock);
        return;
    }

    uint32_t sent = 0, received = 0, out_of_order = 0, max_arrived_seq = 0;
    int sample_count = 0;
    double rtt_sum = 0.0;

    ESP_LOGI(TAG, "STUN loss/RTT probe: %s:%d, %d packets", STUN_HOST, STUN_PORT, STUN_PROBE_COUNT);

    for (uint32_t seq = 1; seq <= STUN_PROBE_COUNT; seq++) {
        uint32_t idx = seq - 1;
        esp_fill_random(probes[idx].txid, 12);
        probes[idx].seq = seq;
        probes[idx].send_time_us = esp_timer_get_time();
        probes[idx].in_use = true;

        uint8_t pkt[20];
        build_stun_binding_request(probes[idx].txid, pkt);
        send(sock, pkt, sizeof(pkt), 0);
        sent++;

        int64_t deadline_us = probes[idx].send_time_us + (int64_t)STUN_PROBE_TIMEOUT_MS * 1000;
        bool got_current = false;

        while (true) {
            int64_t now = esp_timer_get_time();
            int64_t remaining_us = deadline_us - now;
            if (remaining_us <= 0) break;

            struct timeval tv = { .tv_sec = remaining_us / 1000000, .tv_usec = remaining_us % 1000000 };
            setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

            uint8_t buf[64];
            int n = recv(sock, buf, sizeof(buf), 0);
            if (n <= 0) break; // timeout or error -- this probe's window is closed

            uint32_t rx_seq;
            if (!match_binding_response(buf, n, probes, sent, &rx_seq)) continue; // unrelated
            if (arrived[rx_seq - 1]) continue; // duplicate

            arrived[rx_seq - 1] = true;
            received++;
            double rtt_ms = (esp_timer_get_time() - probes[rx_seq - 1].send_time_us) / 1000.0;
            rtt_samples[sample_count++] = rtt_ms;
            rtt_sum += rtt_ms;

            if (rx_seq < max_arrived_seq) {
                out_of_order++;
            } else {
                max_arrived_seq = rx_seq;
            }

            if (rx_seq == seq) { got_current = true; break; }
            // else: credited a late reply to an earlier probe -- keep waiting for this one
        }
        (void)got_current;

        if (seq % 100 == 0) {
            ESP_LOGD(TAG, "STUN probe progress: %" PRIu32 "/%d sent, %" PRIu32 " received",
                     seq, STUN_PROBE_COUNT, received);
        }

        vTaskDelay(pdMS_TO_TICKS(STUN_PROBE_INTERVAL_MS));
    }

    close(sock);

    double loss_pct = sent ? ((double)(sent - received) * 100.0 / sent) : 0.0;
    double ooo_pct = received ? ((double)out_of_order * 100.0 / received) : 0.0;

    double rtt_avg = sample_count ? rtt_sum / sample_count : 0.0;
    double rtt_min = 0.0, rtt_max = 0.0, jitter = 0.0;
    if (sample_count) {
        rtt_min = rtt_max = rtt_samples[0];
        for (int i = 1; i < sample_count; i++) {
            if (rtt_samples[i] < rtt_min) rtt_min = rtt_samples[i];
            if (rtt_samples[i] > rtt_max) rtt_max = rtt_samples[i];
        }
        double var_sum = 0.0;
        for (int i = 0; i < sample_count; i++) {
            double d = rtt_samples[i] - rtt_avg;
            var_sum += d * d;
        }
        jitter = sqrt(var_sum / sample_count); // stddev of RTT, as a jitter proxy
    }

    ESP_LOGI(TAG, "STUN probe done: sent=%" PRIu32 " received=%" PRIu32 " loss=%.2f%% "
                  "out_of_order=%" PRIu32 " (%.2f%%)",
             sent, received, loss_pct, out_of_order, ooo_pct);
    if (sample_count) {
        ESP_LOGI(TAG, "STUN RTT: min=%.1fms avg=%.1fms max=%.1fms jitter(stddev)=%.1fms",
                 rtt_min, rtt_avg, rtt_max, jitter);
    } else {
        ESP_LOGW(TAG, "STUN probe: no replies received at all");
    }

    free(probes); free(arrived); free(rtt_samples);
}

/* ============================================================
 * Public API
 * ============================================================ */
void netdiag_run(void)
{
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("ETH_DEF");
    esp_netif_ip_info_t ip_info;
    if (netif && esp_netif_get_ip_info(netif, &ip_info) == ESP_OK && ip_info.gw.addr != 0) {
        ip_addr_t gw = IPADDR4_INIT(ip_info.gw.addr);
        ping_target("gateway", gw);
    } else {
        ESP_LOGW(TAG, "No gateway address available -- skipping gateway ping");
    }

    ping_host("1.1.1.1");
    ping_host("google.com");

    // Give the pings above a moment to finish before opening the TCP test
    vTaskDelay(pdMS_TO_TICKS(3000));

    tcp_connect_test("google.com", 80);

    stun_udp_loss_probe();
}