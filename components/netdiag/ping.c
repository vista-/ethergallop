#include <errno.h>
#include <math.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include <sys/socket.h>
#include <netdb.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_random.h"

#include "lwip/inet.h"
#include "lwip/inet_chksum.h"
#include "lwip/ip.h"
#include "lwip/icmp.h"

#include "ping.h"

static const char *TAG = "netdiag/ping";

#define PING_COUNT       10
#define PING_INTERVAL_MS 20
#define PING_TIMEOUT_MS  1000
#define PING_DATA_SIZE   32

typedef struct {
    const char *label;
    double *rtt_samples_ms;
    int sample_count;
    int max_samples;
    netdiag_ping_result_t *out;
} ping_ctx_t;

typedef struct {
    struct icmp_echo_hdr hdr;
    uint8_t data[PING_DATA_SIZE];
} icmp_packet_t;


/* ============================================================
 * ICMP checksum
 * ============================================================ */

static uint16_t icmp_checksum(const void *data, size_t len)
{
    return inet_chksum(data, (u16_t)len);
}


/* ============================================================
 * Wait for the matching ICMP reply
 * ============================================================ */

static bool receive_ping_reply(
    int sock,
    uint16_t id,
    uint16_t seq,
    int64_t start_us,
    int64_t *rtt_us)
{
    uint8_t rxbuf[128];

    for (;;) {
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);

        int len = recvfrom(
            sock,
            rxbuf,
            sizeof(rxbuf),
            0,
            (struct sockaddr *)&from,
            &from_len);

        if (len < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK ||
                errno == ETIMEDOUT) {
                return false;
            }

            return false;
        }

        /*
         * Raw IPv4 sockets return:
         *
         *   IPv4 header + ICMP header + payload
         */
        if (len < (int)(sizeof(struct ip_hdr) +
                        sizeof(struct icmp_echo_hdr))) {
            continue;
        }

        struct ip_hdr *iph = (struct ip_hdr *)rxbuf;

        uint16_t ip_header_len = IPH_HL_BYTES(iph);

        if (ip_header_len < sizeof(struct ip_hdr) ||
            len < ip_header_len + (int)sizeof(struct icmp_echo_hdr)) {
            continue;
        }

        struct icmp_echo_hdr *reply =
            (struct icmp_echo_hdr *)(rxbuf + ip_header_len);

        if (reply->type != ICMP_ER)
            continue;

        if (reply->code != 0)
            continue;

        if (reply->id != lwip_htons(id))
            continue;

        if (reply->seqno != lwip_htons(seq))
            continue;

        /*
         * Timestamp as soon as the matching packet has been
         * returned from recvfrom().
         */
        int64_t end_us = esp_timer_get_time();

        *rtt_us = end_us - start_us;

        return true;
    }
}


/* ============================================================
 * One ping
 * ============================================================ */

static bool ping_once(
    int sock,
    const struct sockaddr_in *dest,
    uint16_t id,
    uint16_t seq,
    int64_t *rtt_us)
{
    icmp_packet_t packet;
    memset(&packet, 0, sizeof(packet));

    packet.hdr.type = ICMP_ECHO;
    packet.hdr.code = 0;
    packet.hdr.id = lwip_htons(id);
    packet.hdr.seqno = lwip_htons(seq);

    for (int i = 0; i < PING_DATA_SIZE; i++)
        packet.data[i] = (uint8_t)i;

    packet.hdr.chksum = 0;
    packet.hdr.chksum =
        icmp_checksum(&packet, sizeof(packet));

    /*
     * Start immediately before sendto().
     *
     * esp_timer_get_time() has 1-us resolution.
     */
    int64_t start_us = esp_timer_get_time();

    ssize_t sent = sendto(
        sock,
        &packet,
        sizeof(packet),
        0,
        (const struct sockaddr *)dest,
        sizeof(*dest));

    if (sent != sizeof(packet))
        return false;

    return receive_ping_reply(
        sock,
        id,
        seq,
        start_us,
        rtt_us);
}


/* ============================================================
 * Ping target
 * ============================================================ */

static void ping_target(
    const char *label,
    ip_addr_t target,
    netdiag_ping_result_t *out)
{
    ESP_LOGI(TAG, "Pinging %s...", label);

    int sock = socket(
        AF_INET,
        SOCK_RAW,
        IPPROTO_ICMP);

    if (sock < 0) {
        ESP_LOGE(TAG,
                 "Failed to create ICMP socket: errno=%d",
                 errno);
        return;
    }

    /*
     * recvfrom() timeout.
     */
    struct timeval timeout = {
        .tv_sec = PING_TIMEOUT_MS / 1000,
        .tv_usec = (PING_TIMEOUT_MS % 1000) * 1000,
    };

    if (setsockopt(
            sock,
            SOL_SOCKET,
            SO_RCVTIMEO,
            &timeout,
            sizeof(timeout)) != 0) {
        ESP_LOGE(TAG,
                 "Failed to set SO_RCVTIMEO: errno=%d",
                 errno);
        close(sock);
        return;
    }

    struct sockaddr_in dest = {0};

    dest.sin_family = AF_INET;
    inet_addr_from_ip4addr(
        &dest.sin_addr,
        ip_2_ip4(&target));

    /*
     * Use a random identifier so replies from another
     * ping instance don't get mistaken for ours.
     */
    uint16_t id = (uint16_t)esp_random();

    double rtt[PING_COUNT];
    int received = 0;

    int64_t test_start_us = esp_timer_get_time();

    for (uint16_t seq = 1; seq <= PING_COUNT; seq++) {
        int64_t rtt_us = 0;

        if (ping_once(
                sock,
                &dest,
                id,
                seq,
                &rtt_us)) {

            rtt[received++] =
                (double)rtt_us / 1000.0;

            ESP_LOGD(
                TAG,
                "Ping %s seq=%u RTT=%.2fms",
                label,
                seq,
                (double)rtt_us / 1000.0);
        } else {
            ESP_LOGD(
                TAG,
                "Ping %s seq=%u timeout",
                label,
                seq);
        }

        if (seq < PING_COUNT)
            vTaskDelay(pdMS_TO_TICKS(PING_INTERVAL_MS));
    }

    int64_t test_end_us = esp_timer_get_time();

    close(sock);

    double loss_pct =
        ((double)(PING_COUNT - received) * 100.0) /
        PING_COUNT;

    double rtt_min = 0.0;
    double rtt_max = 0.0;
    double rtt_avg = 0.0;
    double jitter = 0.0;

    if (received > 0) {
        rtt_min = rtt[0];
        rtt_max = rtt[0];

        double sum = 0.0;

        for (int i = 0; i < received; i++) {
            if (rtt[i] < rtt_min)
                rtt_min = rtt[i];

            if (rtt[i] > rtt_max)
                rtt_max = rtt[i];

            sum += rtt[i];
        }

        rtt_avg = sum / received;

        /*
         * Standard deviation of RTT samples.
         */
        double variance = 0.0;

        for (int i = 0; i < received; i++) {
            double d = rtt[i] - rtt_avg;
            variance += d * d;
        }

        jitter = sqrt(variance / received);
    }

    uint32_t total_time_ms =
        (uint32_t)((test_end_us - test_start_us) / 1000);

    ESP_LOGI(
        TAG,
        "Ping %s: sent=%d received=%d loss=%.2f%% time=%" PRIu32 "ms",
        label,
        PING_COUNT,
        received,
        loss_pct,
        total_time_ms);

    if (received > 0) {
        ESP_LOGI(
            TAG,
            "Ping %s RTT: min=%.2fms avg=%.2fms max=%.2fms "
            "jitter(stddev)=%.2fms",
            label,
            rtt_min,
            rtt_avg,
            rtt_max,
            jitter);
    } else {
        ESP_LOGW(
            TAG,
            "Ping %s: no replies received",
            label);
    }

    if (out) {
        *out = (netdiag_ping_result_t){
            .ran = true,
            .sent = PING_COUNT,
            .received = received,
            .loss_pct = (float)loss_pct,
            .rtt_min_ms = (float)rtt_min,
            .rtt_avg_ms = (float)rtt_avg,
            .rtt_max_ms = (float)rtt_max,
            .jitter_ms = (float)jitter,
        };
    }
}


/* ============================================================
 * Public API -- unchanged
 * ============================================================ */

void ping_host(
    const char *host,
    netdiag_ping_result_t *out)
{
    struct addrinfo hints = {
        .ai_family = AF_INET,
        .ai_socktype = SOCK_RAW,
    };

    struct addrinfo *res = NULL;

    if (getaddrinfo(host, NULL, &hints, &res) != 0) {
        ESP_LOGE(TAG,
                 "DNS resolve failed for %s",
                 host);
        return;
    }

    struct sockaddr_in *addr =
        (struct sockaddr_in *)res->ai_addr;

    ip_addr_t target;

    inet_addr_to_ip4addr(
        ip_2_ip4(&target),
        &addr->sin_addr);

    target.type = IPADDR_TYPE_V4;

    freeaddrinfo(res);

    ping_target(host, target, out);
}