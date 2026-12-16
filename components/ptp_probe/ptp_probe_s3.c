#include <stdatomic.h>
#include "announce.h"
#include <string.h>
#include <inttypes.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_netif.h"
#include "connect.h"
#include "diag_cmd.h"
#include "ptp_probe.h"

#define PTP_EVENT_PORT 319
#define PTP_GENERAL_PORT 320
#define PTP_GROUP "224.0.1.129"
#define PTP_MIN_HEADER 34
#define PTP_SYNC 0
#define PTP_DELAY_REQ 1
#define PTP_FOLLOW_UP 8
#define PTP_DELAY_RESP 9
#define PTP_ANNOUNCE 11

static const char *TAG = "ptp_s3";
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static ptp_probe_report_t s_report = {.state = PTP_PROBE_LISTENING, .ptp_detected = false};
static ptp_probe_update_cb_t s_update;
static void *s_update_ctx;
static TaskHandle_t s_task;
static atomic_bool s_reconfigure;
static bool s_domain_selected;
static uint8_t s_selected_domain;
static atomic_bool s_run_now;
static uint8_t s_local_id[8];
static uint16_t s_delay_seq;
static int64_t s_sync_rx_us, s_delay_tx_us;
static int64_t s_follow_ns;
static uint16_t s_sync_seq, s_follow_seq, s_pending_delay_seq;
static bool s_have_sync, s_have_follow, s_have_delay;
static int64_t s_pending_sync_rx_us, s_pending_sync_ns;
static uint8_t s_pending_domain, s_pending_source[10];
static int64_t s_last_rx_us, s_last_announce_us, s_last_sync_us, s_anchor_us, s_anchor_ptp_ns;
static uint8_t s_sync_source[10];
static uint8_t s_sync_domain;
static uint16_t be16(const uint8_t *p);
static uint32_t be32(const uint8_t *p);
static announce_candidate_t s_candidates[ANNOUNCE_CAPACITY];

static void update_candidates(const uint8_t *p, int64_t now)
{
    announce_candidate_t c = {.used = true,
                              .p1 = p[47],
                              .cls = p[48],
                              .accuracy = p[49],
                              .variance = be16(p + 50),
                              .p2 = p[52],
                              .steps = be16(p + 61),
                              .utc = (int16_t)be16(p + 44),
                              .flags = p[7],
                              .domain = p[4],
                              .seen_us = now};
    memcpy(c.source, p + 20, 10);
    memcpy(c.gm, p + 53, 8);
    c = select_announce(s_candidates, c);
    portENTER_CRITICAL(&s_lock);
    bool master_changed = !s_report.master_valid || memcmp(s_report.master_id, c.source, 8) ||
                          s_report.master_port_number != be16(c.source + 8) ||
                          memcmp(s_report.gm_id, c.gm, 8);
    if (master_changed) {
        s_report.sample_valid = s_report.offset_valid = s_report.delay_valid = s_report.ptp_time_valid =
            s_report.rate_valid = false;
        s_report.path_delay_ns = s_report.offset_ns = 0;
        s_anchor_us = s_anchor_ptp_ns = 0;
        s_have_sync = s_have_follow = s_have_delay = false;
        s_last_sync_us = 0;
        s_report.state = PTP_PROBE_MASTER_OBSERVED;
    }
    s_report.master_valid = s_report.gm_valid = s_report.observed_best = s_report.announce_valid = true;
    memcpy(s_report.master_id, c.source, 8);
    s_report.master_port_number = be16(c.source + 8);
    memcpy(s_report.gm_id, c.gm, 8);
    memcpy(s_report.btc_id, c.gm, 8);
    s_report.priority1 = s_report.btc_priority1 = c.p1;
    s_report.clock_class = c.cls;
    s_report.clock_accuracy = c.accuracy;
    s_report.offset_scaled_log_variance = c.variance;
    s_report.priority2 = c.p2;
    s_report.steps_removed = c.steps;
    s_report.utc_offset = c.utc;
    s_report.time_traceable = (c.flags & 0x10) != 0;
    s_report.frequency_traceable = (c.flags & 0x20) != 0;
    s_report.ptp_timescale = (c.flags & 0x08) != 0;
    portEXIT_CRITICAL(&s_lock);
}

static uint16_t be16(const uint8_t *p)
{
    return ((uint16_t)p[0] << 8) | p[1];
}
static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static bool timestamp_ns(const uint8_t *p, int64_t *result)
{
    uint64_t sec = ((uint64_t)be16(p) << 32) | be32(p + 2);
    uint32_t ns = be32(p + 6);
    if (ns >= 1000000000 || sec > (uint64_t)INT64_MAX / 1000000000ULL ||
        (sec == (uint64_t)INT64_MAX / 1000000000ULL && ns > (uint64_t)INT64_MAX % 1000000000ULL))
        return false;
    *result = (int64_t)(sec * 1000000000ULL + ns);
    return true;
}

static void publish(void)
{
    ptp_probe_update_cb_t cb;
    void *ctx;
    portENTER_CRITICAL(&s_lock);
    cb = s_update;
    ctx = s_update_ctx;
    portEXIT_CRITICAL(&s_lock);
    if (cb) cb(ctx);
}

esp_err_t ptp_probe_get_report(ptp_probe_report_t *out)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    int64_t anchor_us, anchor_ns;
    portENTER_CRITICAL(&s_lock);
    *out = s_report;
    anchor_us = s_anchor_us;
    anchor_ns = s_anchor_ptp_ns;
    portEXIT_CRITICAL(&s_lock);
    if (out->ptp_time_valid) out->local_ptp_time_ns = anchor_ns + (esp_timer_get_time() - anchor_us) * 1000;
    return ESP_OK;
}

void ptp_probe_register_update_cb(ptp_probe_update_cb_t cb, void *ctx)
{
    portENTER_CRITICAL(&s_lock);
    s_update = cb;
    s_update_ctx = ctx;
    portEXIT_CRITICAL(&s_lock);
    if (cb) cb(ctx);
}

static void set_state(ptp_probe_state_t state, int32_t status)
{
    portENTER_CRITICAL(&s_lock);
    bool changed = s_report.state != state || s_report.status_code != status;
    s_report.state = state;
    s_report.status_code = status;
    portEXIT_CRITICAL(&s_lock);
    if (changed) publish();
}

static bool parse_ptp(const uint8_t *p, size_t n, int64_t rx_us)
{
    if (n < PTP_MIN_HEADER || (p[1] & 0x0f) != 2) return false;
    uint16_t len = be16(p + 2);
    if (len < PTP_MIN_HEADER || len > n) return false;
    uint8_t type = p[0] & 0x0f;
    uint8_t domain = p[4];
    uint16_t seq = be16(p + 30);
    const uint8_t *src = p + 20;
    s_last_rx_us = rx_us;
    if ((p[0] >> 4) != 0) {
        bool active_default = s_report.ptp_detected &&
                              (rx_us - s_last_announce_us < 5000000 || rx_us - s_last_sync_us < 5000000);
        if (!active_default) {
            portENTER_CRITICAL(&s_lock);
            s_report.domain = domain;
            s_report.transport_specific = p[0] >> 4;
            s_report.state = PTP_PROBE_ERROR;
            s_report.status_code = ESP_ERR_NOT_SUPPORTED;
            s_report.sample_valid = s_report.offset_valid = s_report.delay_valid = s_report.ptp_time_valid =
                s_report.rate_valid = false;
            portEXIT_CRITICAL(&s_lock);
            publish();
        }
        return true;
    }
    if (!s_domain_selected && ((type == PTP_SYNC && len >= 44) || (type == PTP_ANNOUNCE && len >= 64))) {
        s_selected_domain = domain;
        s_domain_selected = true;
    }
    if (s_domain_selected && domain != s_selected_domain) return true;
    if (type == PTP_SYNC && len >= 44) {
        int64_t origin_ns = 0;
        if ((p[6] & 0x02) == 0 && !timestamp_ns(p + 34, &origin_ns)) return false;
        if (s_report.announce_valid &&
            (memcmp(src, s_report.master_id, 8) || be16(src + 8) != s_report.master_port_number ||
             domain != s_report.domain))
            return true;
        s_sync_seq = seq;
        s_sync_rx_us = rx_us;
        s_have_sync = true;
        memcpy(s_sync_source, src, 10);
        s_sync_domain = domain;
        s_last_sync_us = rx_us;
        if ((p[6] & 0x02) == 0) {
            s_follow_seq = seq;
            s_follow_ns = origin_ns;
            s_have_follow = true;
        }
        portENTER_CRITICAL(&s_lock);
        s_report.sync_count++;
        s_report.ptp_detected = true;
        s_report.master_valid = true;
        memcpy(s_report.master_id, src, 8);
        s_report.master_port_number = be16(src + 8);
        s_report.domain = domain;
        s_report.transport_specific = p[0] >> 4;
        s_report.last_rx_age_ms = 0;
        if (s_report.state == PTP_PROBE_LISTENING || s_report.state == PTP_PROBE_ERROR ||
            s_report.state == PTP_PROBE_STALE || s_report.state == PTP_PROBE_MASTER_OBSERVED)
            s_report.state = PTP_PROBE_SYNC_SEEN;
        s_report.status_code = 0;
        portEXIT_CRITICAL(&s_lock);
        publish();
    } else if (type == PTP_FOLLOW_UP && len >= 44) {
        portENTER_CRITICAL(&s_lock);
        s_report.follow_up_count++;
        portEXIT_CRITICAL(&s_lock);
        publish();
        if (!s_have_sync || seq != s_sync_seq || domain != s_sync_domain || memcmp(src, s_sync_source, 10))
            return true;
        int64_t precise_ns;
        if (!timestamp_ns(p + 34, &precise_ns)) return false;
        s_follow_seq = seq;
        s_follow_ns = precise_ns;
        s_have_follow = true;
        portENTER_CRITICAL(&s_lock);
        s_report.last_rx_age_ms = 0;
        portEXIT_CRITICAL(&s_lock);
        publish();
    } else if (type == PTP_ANNOUNCE && len >= 64) {
        s_last_announce_us = rx_us;
        portENTER_CRITICAL(&s_lock);
        s_report.announce_count++;
        s_report.ptp_detected = true;
        s_report.daemon_started = true;
        s_report.domain = domain;
        s_report.transport_specific = p[0] >> 4;
        s_report.last_rx_age_ms = 0;
        if (s_report.state != PTP_PROBE_ESTIMATING && s_report.state != PTP_PROBE_SYNC_SEEN)
            s_report.state = PTP_PROBE_MASTER_OBSERVED;
        s_report.status_code = 0;
        portEXIT_CRITICAL(&s_lock);
        update_candidates(p, rx_us);
        publish();
    } else if (type == PTP_DELAY_RESP && len >= 54) {
        portENTER_CRITICAL(&s_lock);
        s_report.delay_resp_count++;
        portEXIT_CRITICAL(&s_lock);
        publish();
        if (seq == s_pending_delay_seq && memcmp(p + 44, s_local_id, 8) == 0 && be16(p + 52) == 1 &&
            s_have_delay && esp_timer_get_time() - s_delay_tx_us < 5000000 && domain == s_pending_domain &&
            !memcmp(src, s_pending_source, 10)) {
            int64_t master_rx_ns;
            if (!timestamp_ns(p + 34, &master_rx_ns)) return false;
            if (master_rx_ns < s_pending_sync_ns) {
                s_have_delay = false;
                return true;
            }
            int64_t remote_span_ns = master_rx_ns - s_pending_sync_ns;
            int64_t local_span_ns = (s_pending_sync_rx_us - s_delay_tx_us) * 1000;
            // shortcut: ignores correctionField in software timestamps; upgrade if transparent-clock delay
            // accuracy matters.
            int64_t delay = (local_span_ns + remote_span_ns) / 2;
            if (delay >= 0 && delay < 1000000000LL) {
                if (s_pending_sync_ns > INT64_MAX - delay) {
                    s_have_delay = false;
                    return true;
                }
                int64_t new_anchor_ns = s_pending_sync_ns + delay;
                int64_t offset = 0, delta_us = s_pending_sync_rx_us - s_anchor_us;
                if (s_anchor_us && delta_us > 0) offset = new_anchor_ns - (s_anchor_ptp_ns + delta_us * 1000);
                bool have_offset =
                    s_anchor_us && delta_us >= 1000000 && offset < 1000000000LL && offset > -1000000000LL;
                portENTER_CRITICAL(&s_lock);
                s_report.path_delay_ns = delay;
                s_report.delay_valid = s_report.sample_valid = true;
                s_report.offset_ns = offset;
                s_report.offset_valid = have_offset;
                s_report.rate_valid = have_offset;
                if (have_offset) s_report.rate_ppb = (int32_t)((offset * 1000000LL) / delta_us);
                s_report.ptp_time_valid = true;
                s_report.state = PTP_PROBE_ESTIMATING;
                s_report.last_rx_age_ms = 0;
                s_anchor_us = s_pending_sync_rx_us;
                s_anchor_ptp_ns = new_anchor_ns;
                portEXIT_CRITICAL(&s_lock);
                publish();
            }
            s_have_delay = false;
        }
    }
    return true;
}

static int open_ptp_socket(uint16_t port, struct in_addr local)
{
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) return -1;
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    struct sockaddr_in addr = {
        .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    struct ip_mreq mreq = {.imr_multiaddr.s_addr = inet_addr(PTP_GROUP), .imr_interface = local};
    if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void send_delay_req(int fd)
{
    if (!s_have_sync || !s_have_follow || s_sync_seq != s_follow_seq ||
        esp_timer_get_time() - s_sync_rx_us >= 5000000)
        return;
    uint8_t msg[44] = {0};
    msg[0] = PTP_DELAY_REQ;
    msg[1] = 2;
    msg[2] = 0;
    msg[3] = sizeof(msg);
    msg[4] = s_report.domain;
    memcpy(msg + 20, s_local_id, 8);
    msg[28] = 0;
    msg[29] = 1;
    uint16_t seq = ++s_delay_seq;
    msg[30] = seq >> 8;
    msg[31] = seq;
    msg[32] = 1;
    msg[33] = 0x7f;
    struct sockaddr_in dst = {
        .sin_family = AF_INET, .sin_port = htons(PTP_EVENT_PORT), .sin_addr.s_addr = inet_addr(PTP_GROUP)};
    s_delay_tx_us = esp_timer_get_time();
    s_have_delay = true;
    if (s_have_delay) {
        s_pending_sync_rx_us = s_sync_rx_us;
        s_pending_sync_ns = s_follow_ns;
        s_pending_domain = s_sync_domain;
        memcpy(s_pending_source, s_sync_source, 10);
    }
    if (sendto(fd, msg, sizeof(msg), 0, (struct sockaddr *)&dst, sizeof(dst)) == sizeof(msg)) {
        s_pending_delay_seq = seq;
        portENTER_CRITICAL(&s_lock);
        s_report.delay_req_count++;
        portEXIT_CRITICAL(&s_lock);
        publish();
    } else
        s_have_delay = false;
}

static void close_ptp(int *event_fd, int *general_fd)
{
    if (*event_fd >= 0) close(*event_fd);
    if (*general_fd >= 0) close(*general_fd);
    *event_fd = *general_fd = -1;
    s_have_sync = s_have_follow = s_have_delay = false;
}

static void ptp_task(void *arg)
{
    int event_fd = -1, general_fd = -1;
    int64_t last_req_us = 0, last_tick_us = 0;
    for (;;) {
        uint32_t address_id = connect_snapshot(NULL, NULL).ipv4_id;
        if (atomic_exchange(&s_reconfigure, false)) close_ptp(&event_fd, &general_fd);
        if (!address_id || s_report.address_id != address_id) {
            close_ptp(&event_fd, &general_fd);
            portENTER_CRITICAL(&s_lock);
            s_report.address_id = address_id;
            s_report.state = PTP_PROBE_LISTENING;
            s_report.ptp_detected = false;
            s_report.master_valid = false;
            s_report.gm_valid = false;
            s_report.announce_valid = false;
            s_report.observed_best = false;
            s_report.sample_valid = s_report.offset_valid = s_report.delay_valid = s_report.ptp_time_valid =
                false;
            s_report.rate_valid = false;
            s_report.last_rx_age_ms = 0;
            memset(s_report.master_id, 0, sizeof(s_report.master_id));
            memset(s_report.gm_id, 0, sizeof(s_report.gm_id));
            memset(s_report.btc_id, 0, sizeof(s_report.btc_id));
            s_report.path_delay_ns = 0;
            s_report.offset_ns = 0;
            s_report.local_ptp_time_ns = 0;
            s_anchor_us = s_anchor_ptp_ns = 0;
            portEXIT_CRITICAL(&s_lock);
            publish();
            s_last_announce_us = 0;
            s_last_sync_us = 0;
            s_domain_selected = false;
            s_selected_domain = 0;
            s_have_sync = s_have_follow = s_have_delay = false;
            memset(s_candidates, 0, sizeof(s_candidates));
            if (!address_id) ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        if (event_fd < 0) {
            esp_netif_t *netif = esp_netif_get_handle_from_ifkey("ETH_DEF");
            esp_netif_ip_info_t ip = {0};
            if (!netif || esp_netif_get_ip_info(netif, &ip) != ESP_OK || !ip.ip.addr) {
                vTaskDelay(pdMS_TO_TICKS(250));
                continue;
            }
            event_fd = open_ptp_socket(PTP_EVENT_PORT, *(struct in_addr *)&ip.ip.addr);
            general_fd = open_ptp_socket(PTP_GENERAL_PORT, *(struct in_addr *)&ip.ip.addr);
            if (event_fd < 0 || general_fd < 0) {
                int sock_err = errno;
                close_ptp(&event_fd, &general_fd);
                set_state(PTP_PROBE_ERROR, sock_err);
                vTaskDelay(pdMS_TO_TICKS(1000));
                continue;
            }
            set_state(PTP_PROBE_LISTENING, 0);
            ESP_LOGI(TAG, "joined %s on ETH_DEF UDP/319,320", PTP_GROUP);
        }
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(event_fd, &rfds);
        FD_SET(general_fd, &rfds);
        struct timeval tv = {.tv_sec = 0, .tv_usec = 100000};
        int maxfd = event_fd > general_fd ? event_fd : general_fd;
        int ready = select(maxfd + 1, &rfds, NULL, NULL, &tv);
        if (ready < 0 && errno != EINTR) {
            int sock_err = errno;
            close_ptp(&event_fd, &general_fd);
            set_state(PTP_PROBE_ERROR, sock_err);
            continue;
        }
        if (ready > 0)
            for (int i = 0; i < 2; i++) {
                int fd = i ? general_fd : event_fd;
                if (!FD_ISSET(fd, &rfds)) continue;
                uint8_t packet[256];
                ssize_t n = recv(fd, packet, sizeof(packet), 0);
                if (n > 0)
                    parse_ptp(packet, (size_t)n, esp_timer_get_time());
                else if (n < 0 && errno != EINTR && errno != EAGAIN) {
                    int sock_err = errno;
                    close_ptp(&event_fd, &general_fd);
                    set_state(PTP_PROBE_ERROR, sock_err);
                    break;
                }
            }
        int64_t now = esp_timer_get_time();
        if (s_report.master_valid && s_have_sync && s_have_follow && s_sync_seq == s_follow_seq &&
            now - s_sync_rx_us < 5000000 && now - last_req_us >= 1000000) {
            send_delay_req(event_fd);
            last_req_us = now;
        }
        if (now - last_tick_us >= 1000000) {
            portENTER_CRITICAL(&s_lock);
            s_report.uptime_s = (uint32_t)(now / 1000000);
            if (s_report.ptp_detected) {
                s_report.last_rx_age_ms = (uint32_t)((now - s_last_rx_us) / 1000);
                if (s_last_sync_us && now - s_last_sync_us > 5000000) {
                    s_report.sample_valid = s_report.offset_valid = s_report.delay_valid =
                        s_report.ptp_time_valid = s_report.rate_valid = false;
                    s_report.path_delay_ns = s_report.offset_ns = 0;
                    s_report.state = PTP_PROBE_MASTER_OBSERVED;
                    s_anchor_us = s_anchor_ptp_ns = 0;
                    s_have_sync = s_have_follow = s_have_delay = false;
                }
                if (now - s_last_announce_us > 5000000) {
                    s_report.ptp_detected = false;
                    s_report.master_valid = false;
                    s_report.gm_valid = false;
                    s_report.announce_valid = false;
                    s_report.observed_best = false;
                    s_report.ptp_time_valid = false;
                    s_report.offset_valid = false;
                    s_report.delay_valid = false;
                    s_report.sample_valid = false;
                    s_report.rate_valid = false;
                    s_report.state = PTP_PROBE_STALE;
                    memset(s_report.master_id, 0, sizeof(s_report.master_id));
                    memset(s_report.gm_id, 0, sizeof(s_report.gm_id));
                    memset(s_report.btc_id, 0, sizeof(s_report.btc_id));
                    s_report.path_delay_ns = 0;
                    s_report.offset_ns = 0;
                    memset(s_candidates, 0, sizeof(s_candidates));
                    s_anchor_us = s_anchor_ptp_ns = 0;
                    s_domain_selected = false;
                    s_selected_domain = 0;
                }
            }
            portEXIT_CRITICAL(&s_lock);
            publish();
            last_tick_us = now;
        }
        if (atomic_exchange(&s_run_now, false)) last_req_us = 0;
    }
}

static void on_connect(connect_event_t event, void *ctx)
{
    if (event == CONNECT_EVENT_GOT_IP) s_reconfigure = true;
    if (s_task) xTaskNotifyGive(s_task);
}
static void cmd_trigger(void *ctx)
{
    (void)ctx;
    s_run_now = true;
    if (s_task) xTaskNotifyGive(s_task);
}

esp_err_t ptp_probe_start(bool use_software_clock)
{
    (void)use_software_clock;
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("ETH_DEF");
    if (netif) {
        uint8_t mac[6];
        if (esp_netif_get_mac(netif, mac) == ESP_OK) {
            s_local_id[0] = mac[0] ^ 2;
            s_local_id[1] = mac[1];
            s_local_id[2] = mac[2];
            s_local_id[3] = 0xff;
            s_local_id[4] = 0xfe;
            s_local_id[5] = mac[3];
            s_local_id[6] = mac[4];
            s_local_id[7] = mac[5];
        }
    }
    memcpy(s_report.local_id, s_local_id, sizeof(s_local_id));
    s_report.hw_clock_backend = false;
    s_report.daemon_started = true;
    s_report.uptime_s = (uint32_t)(esp_timer_get_time() / 1000000);
    s_report.state = PTP_PROBE_LISTENING;
    strlcpy(s_report.timestamp_mode, "software/receive-task", sizeof(s_report.timestamp_mode));
    esp_err_t err = connect_register_event_cb(on_connect, NULL);
    if (err != ESP_OK) return err;
    if (xTaskCreate(ptp_task, "ptp_s3", 6144, NULL, 5, &s_task) != pdPASS) return ESP_ERR_NO_MEM;
    diag_cmd_register("ptp", "PTP packet diagnostic", cmd_trigger, NULL);
    return ESP_OK;
}
