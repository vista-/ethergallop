#include <errno.h>
#include <inttypes.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <netdb.h>
#include <unistd.h>
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "lwip/inet.h"
#include "lwip/prot/ip4.h"
#include "route_probe.h"

#define ROUTE_PROBE_TIMEOUT_MS 1000
#define ROUTE_PROBE_MTR_INTERVAL_US 1000000
#define ROUTE_PROBE_WAIT_SLICE_US 50000
#define ICMP_HEADER_SIZE 8
#define IPV4_MIN_HEADER_SIZE 20
#define ICMP_ECHO_REQUEST 8
#define ICMP_ECHO_REPLY 0
#define ICMP_DEST_UNREACHABLE 3
#define ICMP_TIME_EXCEEDED 11
#define ICMP6_ECHO_REQUEST 128
#define ICMP6_ECHO_REPLY 129
#define ICMP6_DEST_UNREACHABLE 1
#define ICMP6_TIME_EXCEEDED 3

static const char *TAG = "route_probe";

typedef struct {
    route_probe_mode_t mode;
    char host[ROUTE_PROBE_HOST_MAX];
    uint8_t ttl;
} route_probe_request_t;

typedef struct {
    uint16_t id;
    uint16_t sequence;
    int64_t sent_at_us;
    bool pending;
} pending_probe_t;

typedef struct {
    struct sockaddr_storage addr;
    socklen_t len;
    int family;
} probe_target_t;

typedef struct {
    route_probe_status_t status;
    char responder[ROUTE_PROBE_ADDRESS_MAX];
    float rtt_ms;
    uint16_t id;
    uint16_t sequence;
} received_probe_t;

static QueueHandle_t s_request_queue;
static SemaphoreHandle_t s_state_mutex;
static TaskHandle_t s_worker_task;
static bool s_started;
static bool s_busy;
static bool s_stop_requested;
static route_probe_report_t s_report;
static route_probe_report_cb_t s_report_cb;
static void *s_report_cb_ctx;

static uint16_t read_u16_be(const uint8_t *bytes)
{
    return (uint16_t)((uint16_t)bytes[0] << 8) | bytes[1];
}

static void write_u16_be(uint8_t *bytes, uint16_t value)
{
    bytes[0] = (uint8_t)(value >> 8);
    bytes[1] = (uint8_t)value;
}

static uint16_t icmp_checksum(const uint8_t *data, size_t length)
{
    uint32_t sum = 0;
    while (length >= 2) {
        sum += read_u16_be(data);
        data += 2;
        length -= 2;
    }
    if (length) sum += (uint16_t)data[0] << 8;
    while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
    return (uint16_t)~sum;
}

static bool request_stop_requested(void)
{
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    bool stop = s_stop_requested;
    xSemaphoreGive(s_state_mutex);
    return stop;
}

static void publish_report(const route_probe_report_t *report)
{
    route_probe_report_cb_t cb;
    void *ctx;
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    s_report = *report;
    cb = s_report_cb;
    ctx = s_report_cb_ctx;
    xSemaphoreGive(s_state_mutex);
    if (cb) cb(ctx);
}

static void complete_report(route_probe_report_t *report)
{
    route_probe_report_cb_t cb;
    void *ctx;
    report->active = false;
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    s_busy = false;
    s_stop_requested = false;
    s_report = *report;
    cb = s_report_cb;
    ctx = s_report_cb_ctx;
    xSemaphoreGive(s_state_mutex);
    if (cb) cb(ctx);
}

static bool resolve_target(const char *host, probe_target_t *target, int *error_code)
{
    struct addrinfo hints = {
        .ai_family = AF_UNSPEC,
        .ai_socktype = SOCK_RAW,
    };
    struct addrinfo *result = NULL;
    int err = getaddrinfo(host, NULL, &hints, &result);
    if (err != 0) {
        *error_code = err;
        return false;
    }
    struct addrinfo *chosen = result;
    /* Preserve historical IPv4 preference when both records are available. */
    for (struct addrinfo *it = result; it; it = it->ai_next) {
        if (it->ai_family == AF_INET) { chosen = it; break; }
    }
    if (!chosen || (chosen->ai_family != AF_INET && chosen->ai_family != AF_INET6) ||
        chosen->ai_addrlen > sizeof(target->addr)) {
        if (result) freeaddrinfo(result);
        *error_code = EAI_FAIL;
        return false;
    }
    memset(target, 0, sizeof(*target));
    memcpy(&target->addr, chosen->ai_addr, chosen->ai_addrlen);
    target->len = chosen->ai_addrlen;
    target->family = chosen->ai_family;
    freeaddrinfo(result);
    return true;
}

static int open_probe_socket(int family, int *error_code)
{
    int sock = socket(family, SOCK_RAW, family == AF_INET ? IPPROTO_ICMP : IPPROTO_ICMPV6);
    if (sock < 0) {
        *error_code = errno;
        return -1;
    }
    return sock;
}

static int send_probe(int sock, const probe_target_t *target, uint8_t ttl,
                      uint16_t id, uint16_t sequence, int64_t *sent_at_us)
{
    uint8_t packet[ICMP_HEADER_SIZE] = {0};
    packet[0] = target->family == AF_INET ? ICMP_ECHO_REQUEST : ICMP6_ECHO_REQUEST;
    write_u16_be(packet + 4, id);
    write_u16_be(packet + 6, sequence);
    if (target->family == AF_INET) write_u16_be(packet + 2, icmp_checksum(packet, sizeof(packet)));
    int ttl_opt = ttl;
    int level = target->family == AF_INET ? IPPROTO_IP : IPPROTO_IPV6;
    int option = target->family == AF_INET ? IP_TTL : IPV6_UNICAST_HOPS;
    if (setsockopt(sock, level, option, &ttl_opt, sizeof(ttl_opt)) != 0) return errno;
    ssize_t sent = sendto(sock, packet, sizeof(packet), 0,
                          (const struct sockaddr *)&target->addr, target->len);
    *sent_at_us = esp_timer_get_time();
    if (sent < 0) { ESP_LOGE(TAG, "sendto: errno %d", errno); return errno; };
    if (sent != sizeof(packet)) return EIO;
    return 0;
}

static bool decode_response(const uint8_t *packet, size_t packet_len,
                            const struct sockaddr_storage *from, int family,
                            received_probe_t *response)
{
    if (family == AF_INET6) {
        const uint8_t *icmp = packet;
        size_t icmp_len = packet_len;
        /* Some lwIP configurations include the outer IPv6 header, others expose ICMPv6 only. */
        if (packet_len >= 40 && (packet[0] >> 4) == 6) {
            size_t off = 40;
            uint8_t next = packet[6];
            while (next == 0 || next == 43 || next == 60 || next == 44) {
                if (off + 8 > packet_len) return false;
                uint8_t following = packet[off];
                size_t ext_len = next == 44 ? 8 : ((size_t)packet[off + 1] + 1) * 8;
                if (ext_len > packet_len - off) return false;
                next = following; off += ext_len;
            }
            if (next != IPPROTO_ICMPV6) return false;
            icmp = packet + off; icmp_len = packet_len - off;
        }
        if (icmp_len < ICMP_HEADER_SIZE) return false;
        uint8_t type = icmp[0];
        if (type == ICMP6_ECHO_REPLY) {
            response->id = read_u16_be(icmp + 4); response->sequence = read_u16_be(icmp + 6);
            response->status = ROUTE_PROBE_ECHO_REPLY;
        } else if (type == ICMP6_TIME_EXCEEDED || type == ICMP6_DEST_UNREACHABLE) {
            const uint8_t *quoted = icmp + ICMP_HEADER_SIZE;
            size_t quoted_len = icmp_len - ICMP_HEADER_SIZE;
            if (quoted_len < 40 || (quoted[0] >> 4) != 6) return false;
            uint8_t next = quoted[6]; size_t off = 40;
            while (next == 0 || next == 43 || next == 60 || next == 44) {
                if (off + 8 > quoted_len) return false;
                uint8_t following = quoted[off];
                size_t ext_len = next == 44 ? 8 : ((size_t)quoted[off + 1] + 1) * 8;
                if (ext_len > quoted_len - off) return false;
                next = following; off += ext_len;
            }
            if (next != IPPROTO_ICMPV6 || quoted_len - off < ICMP_HEADER_SIZE ||
                quoted[off] != ICMP6_ECHO_REQUEST) return false;
            response->id = read_u16_be(quoted + off + 4); response->sequence = read_u16_be(quoted + off + 6);
            response->status = type == ICMP6_TIME_EXCEEDED && icmp[1] == 0 ? ROUTE_PROBE_TTL_EXCEEDED :
                               type == ICMP6_DEST_UNREACHABLE ? ROUTE_PROBE_DEST_UNREACHABLE : ROUTE_PROBE_ICMP_ERROR;
        } else return false;
        if (!inet_ntop(AF_INET6, &((const struct sockaddr_in6 *)from)->sin6_addr,
                       response->responder, sizeof(response->responder))) response->responder[0] = '\0';
        return true;
    }
    if (packet_len < IPV4_MIN_HEADER_SIZE + ICMP_HEADER_SIZE) return false;
    if ((packet[0] >> 4) != 4 || packet[9] != IPPROTO_ICMP) return false;

    size_t outer_header_len = (packet[0] & 0x0f) * 4;
    if (outer_header_len < IPV4_MIN_HEADER_SIZE ||
        packet_len < outer_header_len + ICMP_HEADER_SIZE) return false;

    const uint8_t *icmp = packet + outer_header_len;
    uint8_t type = icmp[0];
    if (type == ICMP_ECHO_REPLY) {
        response->id = read_u16_be(icmp + 4);
        response->sequence = read_u16_be(icmp + 6);
        response->status = ROUTE_PROBE_ECHO_REPLY;
    } else if (type == ICMP_TIME_EXCEEDED || type == ICMP_DEST_UNREACHABLE) {
        const uint8_t *quoted_ip = icmp + ICMP_HEADER_SIZE;
        size_t quoted_len = packet_len - outer_header_len - ICMP_HEADER_SIZE;
        if (quoted_len < IPV4_MIN_HEADER_SIZE ||
            (quoted_ip[0] >> 4) != 4 || quoted_ip[9] != IPPROTO_ICMP) return false;
        size_t quoted_header_len = (quoted_ip[0] & 0x0f) * 4;
        if (quoted_header_len < IPV4_MIN_HEADER_SIZE ||
            quoted_len < quoted_header_len + ICMP_HEADER_SIZE) return false;
        const uint8_t *quoted_icmp = quoted_ip + quoted_header_len;
        if (quoted_icmp[0] != ICMP_ECHO_REQUEST) return false;
        response->id = read_u16_be(quoted_icmp + 4);
        response->sequence = read_u16_be(quoted_icmp + 6);
        response->status = type == ICMP_TIME_EXCEEDED && icmp[1] == 0 ?
                           ROUTE_PROBE_TTL_EXCEEDED :
                           type == ICMP_DEST_UNREACHABLE ?
                           ROUTE_PROBE_DEST_UNREACHABLE : ROUTE_PROBE_ICMP_ERROR;
    } else {
        return false;
    }

    if (!inet_ntop(AF_INET, &((const struct sockaddr_in *)from)->sin_addr, response->responder,
                   sizeof(response->responder))) {
        response->responder[0] = '\0';
    }
    return true;
}

static int receive_matching(int sock, pending_probe_t *probes, size_t probe_count,
                            int64_t deadline_us, bool stop_on_request, int family,
                            received_probe_t *response, int *error_code)
{
    uint8_t packet[128];
    while (esp_timer_get_time() < deadline_us) {
        if (stop_on_request && request_stop_requested()) return -2;
        int64_t remaining_us = deadline_us - esp_timer_get_time();
        if (remaining_us <= 0) break;
        if (remaining_us > ROUTE_PROBE_WAIT_SLICE_US) {
            remaining_us = ROUTE_PROBE_WAIT_SLICE_US;
        }
        struct timeval timeout = {
            .tv_sec = remaining_us / 1000000,
            .tv_usec = remaining_us % 1000000,
        };
        fd_set read_set;
        FD_ZERO(&read_set);
        FD_SET(sock, &read_set);
        int ready = select(sock + 1, &read_set, NULL, NULL, &timeout);
        if (ready < 0) {
            if (errno == EINTR) continue;
            *error_code = errno;
            return -1;
        }
        if (ready == 0) continue;

        struct sockaddr_storage from = {0};
        socklen_t from_len = sizeof(from);
        ssize_t received = recvfrom(sock, packet, sizeof(packet), 0,
                                   (struct sockaddr *)&from, &from_len);
        if (received < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            *error_code = errno;
            return -1;
        }
        received_probe_t decoded = {0};
        if (!decode_response(packet, received, &from, family, &decoded)) continue;
        for (size_t i = 0; i < probe_count; i++) {
            if (probes[i].pending && probes[i].id == decoded.id &&
                probes[i].sequence == decoded.sequence) {
                decoded.rtt_ms = (float)(esp_timer_get_time() - probes[i].sent_at_us) / 1000.0f;
                *response = decoded;
                probes[i].pending = false;
                return (int)i + 1;
            }
        }
    }
    return 0;
}

static void store_response(route_probe_hop_t *hop, const received_probe_t *response)
{
    hop->status = response->status;
    strlcpy(hop->responder, response->responder, sizeof(hop->responder));
    hop->rtt_ms = response->rtt_ms;
    hop->error_code = 0;
}

static void run_ping(const route_probe_request_t *request, route_probe_report_t *report)
{
    probe_target_t target = {0};
    int error_code = 0;
    report->hop_count = 1;
    report->hops[0].ttl = request->ttl;
    report->hops[0].status = ROUTE_PROBE_TIMEOUT;
    if (!resolve_target(request->host, &target, &error_code)) {
        report->error_code = error_code;
        report->hops[0].status = ROUTE_PROBE_RESOLVE_ERROR;
        report->hops[0].error_code = error_code;
        return;
    }

    report->family = target.family;
    int sock = open_probe_socket(target.family, &error_code);
    if (sock < 0) {
        report->error_code = error_code;
        report->hops[0].status = ROUTE_PROBE_SEND_ERROR;
        report->hops[0].error_code = error_code;
        ESP_LOGE(TAG, "ping send error - open probe socket");
        return;
    }

    uint16_t id = (uint16_t)esp_random();
    uint16_t sequence = (uint16_t)(esp_random() | 1);
    pending_probe_t pending = { .id = id, .sequence = sequence };
    error_code = send_probe(sock, &target, request->ttl, id, sequence,
                            &pending.sent_at_us);
    if (error_code) {
        report->error_code = error_code;
        report->hops[0].status = ROUTE_PROBE_SEND_ERROR;
        report->hops[0].error_code = error_code;
        ESP_LOGE(TAG, "ping send error - send probe - %d", error_code);
    } else {
        pending.pending = true;
        received_probe_t response;
        int result = receive_matching(sock, &pending, 1,
                                      pending.sent_at_us + ROUTE_PROBE_TIMEOUT_MS * 1000LL,
                                      false, target.family, &response, &error_code);
        if (result == 1) {
            store_response(&report->hops[0], &response);
        } else if (result < 0) {
            report->error_code = error_code;
            report->hops[0].status = ROUTE_PROBE_SEND_ERROR;
            report->hops[0].error_code = error_code;
            ESP_LOGE(TAG, "ping send error - receive matching");
        }
    }
    close(sock);
}

static void run_traceroute(const route_probe_request_t *request,
                           route_probe_report_t *report)
{
    probe_target_t target = {0};
    int error_code = 0;
    if (!resolve_target(request->host, &target, &error_code)) {
        report->error_code = error_code;
        return;
    }
    report->family = target.family;
    int sock = open_probe_socket(target.family, &error_code);
    if (sock < 0) {
        report->error_code = error_code;
        return;
    }

    uint16_t id = (uint16_t)esp_random();
    uint16_t sequence = (uint16_t)esp_random();
    for (uint16_t ttl = 1; ttl <= ROUTE_PROBE_MAX_HOPS; ttl++) {
        if (request_stop_requested()) break;
        route_probe_hop_t *hop = &report->hops[report->hop_count++];
        hop->ttl = (uint8_t)ttl;
        hop->status = ROUTE_PROBE_TIMEOUT;
        pending_probe_t pending = { .id = id, .sequence = ++sequence };
        error_code = send_probe(sock, &target, (uint8_t)ttl, id, pending.sequence,
                                &pending.sent_at_us);
        if (error_code) {
            hop->status = ROUTE_PROBE_SEND_ERROR;
            hop->error_code = error_code;
            report->error_code = error_code;
            break;
        }
        pending.pending = true;
        received_probe_t response;
        int result = receive_matching(sock, &pending, 1,
                                      pending.sent_at_us + ROUTE_PROBE_TIMEOUT_MS * 1000LL,
                                      true, target.family, &response, &error_code);
        if (result == 1) {
            store_response(hop, &response);
            if (response.status == ROUTE_PROBE_ECHO_REPLY ||
                response.status == ROUTE_PROBE_DEST_UNREACHABLE) break;
        } else if (result < 0 && result != -2) {
            hop->status = ROUTE_PROBE_SEND_ERROR;
            hop->error_code = error_code;
            report->error_code = error_code;
            break;
        } else if (result == -2) {
            break;
        }
    }
    close(sock);
}

static uint16_t terminal_ttl(const route_probe_report_t *report)
{
    for (uint16_t i = 0; i < report->hop_count; i++) {
        if (report->hops[i].status == ROUTE_PROBE_ECHO_REPLY ||
            report->hops[i].status == ROUTE_PROBE_DEST_UNREACHABLE) {
            return report->hops[i].ttl;
        }
    }
    return 0;
}

/* Wait until deadline, stamping replies as they arrive. Returns false on stop/error. */
static bool wait_collect(int sock, pending_probe_t *pending, size_t count,
                         int64_t deadline_us, int family, route_probe_report_t *report)
{
    for (;;) {
        received_probe_t response;
        int error_code = 0;
        int index = receive_matching(sock, pending, count, deadline_us,
                                     true, family, &response, &error_code);
        if (index > 0) {
            store_response(&report->hops[index - 1], &response);
        } else if (index == 0) {
            return true;
        } else {
            if (index != -2) report->error_code = error_code;
            return false;
        }
    }
}

static bool run_mtr_round(int sock, const probe_target_t *target,
                          uint16_t id, uint16_t *sequence, uint16_t max_ttl,
                          route_probe_report_t *report)
{
    static pending_probe_t pending[ROUTE_PROBE_MAX_HOPS];
    memset(pending, 0, sizeof(pending));
    report->round++;
    report->hop_count = max_ttl;
    int64_t slot_us = ROUTE_PROBE_MTR_INTERVAL_US / max_ttl;
    for (uint16_t ttl = 1; ttl <= max_ttl; ttl++) {
        if (request_stop_requested()) return false;
        route_probe_hop_t *hop = &report->hops[ttl - 1];
        *hop = (route_probe_hop_t){ .ttl = (uint8_t)ttl, .status = ROUTE_PROBE_TIMEOUT };
        pending[ttl - 1].id = id;
        pending[ttl - 1].sequence = ++(*sequence);
        int error_code = send_probe(sock, target, (uint8_t)ttl, id,
                                    pending[ttl - 1].sequence,
                                    &pending[ttl - 1].sent_at_us);
        if (error_code) {
            hop->status = ROUTE_PROBE_SEND_ERROR;
            hop->error_code = error_code;
        } else {
            pending[ttl - 1].pending = true;
        }
        int64_t slot_end = (error_code ? esp_timer_get_time()
                                       : pending[ttl - 1].sent_at_us) + slot_us;
        if (!wait_collect(sock, pending, ttl, slot_end, target->family, report)) return false;
    }

    if (!wait_collect(sock, pending, max_ttl,
                     esp_timer_get_time() + ROUTE_PROBE_TIMEOUT_MS * 1000LL, target->family, report)) {
        return false;
    }
    for (uint16_t i = 0; i < max_ttl; i++) {
        if (pending[i].pending) pending[i].pending = false;
    }
    return true;
}

static void run_mtr(const route_probe_request_t *request,
                    route_probe_report_t *report)
{
    probe_target_t target = {0};
    int error_code = 0;
    if (!resolve_target(request->host, &target, &error_code)) {
        report->error_code = error_code;
        return;
    }
    report->family = target.family;
    int sock = open_probe_socket(target.family, &error_code);
    if (sock < 0) {
        report->error_code = error_code;
        return;
    }

    uint16_t id = (uint16_t)esp_random();
    uint16_t sequence = (uint16_t)esp_random();
    uint16_t max_ttl = ROUTE_PROBE_DISCOVERY_TTL;
    while (!request_stop_requested()) {
        id++;
        if (!run_mtr_round(sock, &target, id, &sequence, max_ttl, report)) break;
        uint16_t found_terminal = terminal_ttl(report);
        if (found_terminal) {
            max_ttl = found_terminal;
            report->hop_count = found_terminal;
        } else {
            max_ttl = ROUTE_PROBE_DISCOVERY_TTL;
        }
        publish_report(report);
    }
    close(sock);
}

static void route_probe_worker(void *arg)
{
    static route_probe_report_t report;
    route_probe_request_t request;
    for (;;) {
        if (xQueueReceive(s_request_queue, &request, portMAX_DELAY) != pdTRUE) continue;
        memset(&report, 0, sizeof(report));
        report.valid = true;
        report.active = true;
        report.mode = request.mode;
        strlcpy(report.target, request.host, sizeof(report.target));
        switch (request.mode) {
            case ROUTE_PROBE_MODE_PING:
                run_ping(&request, &report);
                break;
            case ROUTE_PROBE_MODE_TRACEROUTE:
                run_traceroute(&request, &report);
                break;
            case ROUTE_PROBE_MODE_MTR:
                run_mtr(&request, &report);
                break;
        }
        if (report.error_code) {
            ESP_LOGE(TAG, "%s for %s failed with error code %d %d",
                     route_probe_mode_name(report.mode), report.target,
                     report.error_code, report.hops[0].status);
        }
        complete_report(&report);
    }
}

esp_err_t route_probe_start(void)
{
    if (s_started) return ESP_ERR_INVALID_STATE;
    s_state_mutex = xSemaphoreCreateMutex();
    if (!s_state_mutex) return ESP_ERR_NO_MEM;
    s_request_queue = xQueueCreate(1, sizeof(route_probe_request_t));
    if (!s_request_queue) {
        vSemaphoreDelete(s_state_mutex);
        s_state_mutex = NULL;
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreatePinnedToCore(route_probe_worker, "route_probe", 8192, NULL, 10,
                    &s_worker_task, 1) != pdPASS) {
        vQueueDelete(s_request_queue);
        vSemaphoreDelete(s_state_mutex);
        s_request_queue = NULL;
        s_state_mutex = NULL;
        return ESP_ERR_NO_MEM;
    }
    s_started = true;
    return ESP_OK;
}

static esp_err_t enqueue_request(route_probe_mode_t mode, const char *host, uint8_t ttl)
{
    if (!host || !host[0]) return ESP_ERR_INVALID_ARG;
    size_t host_len = strnlen(host, ROUTE_PROBE_HOST_MAX);
    if (host_len == 0 || host_len >= ROUTE_PROBE_HOST_MAX) return ESP_ERR_INVALID_ARG;
    for (size_t i = 0; i < host_len; i++) {
        if ((unsigned char)host[i] <= 0x20 || (unsigned char)host[i] > 0x7e) {
            return ESP_ERR_INVALID_ARG;
        }
    }
    if (mode == ROUTE_PROBE_MODE_PING && ttl == 0) return ESP_ERR_INVALID_ARG;
    if (!s_started) return ESP_ERR_INVALID_STATE;

    route_probe_request_t request = { .mode = mode, .ttl = ttl };
    strlcpy(request.host, host, sizeof(request.host));
    route_probe_report_cb_t cb;
    void *ctx;
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    if (s_busy) {
        xSemaphoreGive(s_state_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    if (xQueueSend(s_request_queue, &request, 0) != pdTRUE) {
        xSemaphoreGive(s_state_mutex);
        return ESP_ERR_NO_MEM;
    }
    s_busy = true;
    s_stop_requested = false;
    memset(&s_report, 0, sizeof(s_report));
    s_report.valid = true;
    s_report.active = true;
    s_report.mode = mode;
    strlcpy(s_report.target, host, sizeof(s_report.target));
    cb = s_report_cb;
    ctx = s_report_cb_ctx;
    xSemaphoreGive(s_state_mutex);
    if (cb) cb(ctx);
    return ESP_OK;
}

esp_err_t route_probe_ping(const char *host, uint8_t ttl)
{
    return enqueue_request(ROUTE_PROBE_MODE_PING, host, ttl);
}

esp_err_t route_probe_traceroute(const char *host)
{
    return enqueue_request(ROUTE_PROBE_MODE_TRACEROUTE, host, 0);
}

esp_err_t route_probe_mtr(const char *host)
{
    return enqueue_request(ROUTE_PROBE_MODE_MTR, host, 0);
}

esp_err_t route_probe_stop(void)
{
    if (!s_started) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    if (!s_busy || s_report.mode != ROUTE_PROBE_MODE_MTR) {
        xSemaphoreGive(s_state_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    s_stop_requested = true;
    xSemaphoreGive(s_state_mutex);
    return ESP_OK;
}

bool route_probe_copy_report(route_probe_report_t *report)
{
    if (!report || !s_started) return false;
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    *report = s_report;
    xSemaphoreGive(s_state_mutex);
    return report->valid;
}

esp_err_t route_probe_register_report_cb(route_probe_report_cb_t cb, void *ctx)
{
    if (!cb) return ESP_ERR_INVALID_ARG;
    if (!s_started) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    if (s_report_cb) {
        xSemaphoreGive(s_state_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    s_report_cb = cb;
    s_report_cb_ctx = ctx;
    bool have_report = s_report.valid;
    xSemaphoreGive(s_state_mutex);
    if (have_report) cb(ctx);
    return ESP_OK;
}

const char *route_probe_mode_name(route_probe_mode_t mode)
{
    switch (mode) {
        case ROUTE_PROBE_MODE_PING: return "ping";
        case ROUTE_PROBE_MODE_TRACEROUTE: return "traceroute";
        case ROUTE_PROBE_MODE_MTR: return "mtr";
        default: return "unknown";
    }
}

const char *route_probe_status_name(route_probe_status_t status)
{
    switch (status) {
        case ROUTE_PROBE_ECHO_REPLY: return "echoReply";
        case ROUTE_PROBE_TTL_EXCEEDED: return "ttlExceeded";
        case ROUTE_PROBE_DEST_UNREACHABLE: return "destinationUnreachable";
        case ROUTE_PROBE_ICMP_ERROR: return "icmpError";
        case ROUTE_PROBE_TIMEOUT: return "timeout";
        case ROUTE_PROBE_SEND_ERROR: return "sendError";
        case ROUTE_PROBE_RESOLVE_ERROR: return "resolveError";
        default: return "unknown";
    }
}
