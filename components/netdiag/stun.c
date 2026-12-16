#include <string.h>
#include "rtt.h"
#include <sys/socket.h>
#include <netdb.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include "stun_proto.h"
#include "connect.h"
#include "stun.h"

static const char *TAG = "netdiag/stun";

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
#define STUN_PROBE_COUNT 100
#define STUN_PROBE_TIMEOUT_MS 200  // per-probe wait for a matching reply
#define STUN_PROBE_INTERVAL_MS 10  // gap between probes
typedef struct {
    uint8_t txid[12];
    uint32_t seq;
    int64_t send_time_us;
    bool in_use;
} stun_probe_t;

static void build_stun_binding_request(const uint8_t txid[12], stun_msg_hdr_t *out)
{
    out->msg_type = htons(STUN_MSG_TYPE_BINDING_REQUEST);
    out->msg_length = htons(0); // no attributes
    out->magic_cookie = htonl(STUN_MAGIC_COOKIE);
    memcpy(out->transaction_id, txid, 12);
}

/* Returns true and fills *out_seq if buf is a STUN Binding Success
 * Response whose transaction ID matches a probe we sent. */
static bool match_binding_response(const uint8_t *buf, int len,
                                    stun_probe_t *probes, uint32_t sent_so_far,
                                    uint32_t *out_seq)
{
    if (len < (int)sizeof(stun_msg_hdr_t)) return false;
    const stun_msg_hdr_t *hdr = (const stun_msg_hdr_t *)buf;
    if (ntohs(hdr->msg_type) != STUN_MSG_TYPE_BINDING_SUCCESS) return false;
    if (ntohl(hdr->magic_cookie) != STUN_MAGIC_COOKIE) return false;

    for (uint32_t i = 0; i < sent_so_far; i++) {
        if (probes[i].in_use && memcmp(probes[i].txid, hdr->transaction_id, 12) == 0) {
            *out_seq = probes[i].seq;
            return true;
        }
    }
    return false; // unrelated datagram
}

void stun_udp_loss_probe(netdiag_stun_result_t *out)
{
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM };
    struct addrinfo *res;
    if (getaddrinfo(STUN_HOST, NULL, &hints, &res) != 0) {
        if (out) out->status = TEST_DNS;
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

    ESP_LOGI(TAG, "STUN loss/RTT probe: %s:%d, %d packets", STUN_HOST, STUN_PORT, STUN_PROBE_COUNT);

    for (uint32_t seq = 1; seq <= STUN_PROBE_COUNT; seq++) {
        if (!connect_snapshot(NULL, NULL).link_id) {
            ESP_LOGW(TAG, "STUN probe: link down, aborting early at %" PRIu32 "/%d sent",
                     sent, STUN_PROBE_COUNT);
            break;
        }

        uint32_t idx = seq - 1;
        esp_fill_random(probes[idx].txid, 12);
        probes[idx].seq = seq;
        probes[idx].send_time_us = esp_timer_get_time();
        probes[idx].in_use = true;

        stun_msg_hdr_t pkt;
        build_stun_binding_request(probes[idx].txid, &pkt);
        send(sock, &pkt, sizeof(pkt), 0);
        sent++;

        int64_t deadline_us = probes[idx].send_time_us + (int64_t)STUN_PROBE_TIMEOUT_MS * 1000;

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

            if (rx_seq < max_arrived_seq) {
                out_of_order++;
            } else {
                max_arrived_seq = rx_seq;
            }

            if (rx_seq == seq) break;
            // else: credited a late reply to an earlier probe -- keep waiting for this one
        }

        if (seq % 100 == 0) {
            ESP_LOGI(TAG, "STUN probe progress: %" PRIu32 "/%d sent, %" PRIu32 " received",
                     seq, STUN_PROBE_COUNT, received);
        }

        vTaskDelay(pdMS_TO_TICKS(STUN_PROBE_INTERVAL_MS));
    }

    close(sock);

    double loss_pct = sent ? ((double)(sent - received) * 100.0 / sent) : 0.0;
    double ooo_pct = received ? ((double)out_of_order * 100.0 / received) : 0.0;

    rtt_stats_t rtt = rtt_stats(rtt_samples, sample_count);
    ESP_LOGI(TAG, "STUN probe done: sent=%" PRIu32 " received=%" PRIu32 " loss=%.2f%% "
                  "out_of_order=%" PRIu32 " (%.2f%%)",
             sent, received, loss_pct, out_of_order, ooo_pct);
    if (sample_count) {
        ESP_LOGI(TAG, "STUN RTT: min=%.1fms avg=%.1fms max=%.1fms jitter(stddev)=%.1fms",
                 rtt.min, rtt.avg, rtt.max, rtt.jitter);
    } else {
        ESP_LOGW(TAG, "STUN probe: no replies received at all");
    }

    if (out) {
        *out = (netdiag_stun_result_t){
            .sent = sent,
            .received = received,
            .out_of_order = out_of_order,
            .loss_pct = (float)loss_pct,
            .ooo_pct = (float)ooo_pct,
            .rtt_min_ms = (float)rtt.min,
            .rtt_avg_ms = (float)rtt.avg,
            .rtt_max_ms = (float)rtt.max,
            .jitter_ms = (float)rtt.jitter,
        };
    }

    free(probes); free(arrived); free(rtt_samples);
}
