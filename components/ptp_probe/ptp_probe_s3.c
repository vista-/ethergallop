#include <stdatomic.h>
#include "announce.h"
#include <string.h>
#include <inttypes.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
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
#include "esp_vfs_l2tap.h"
#include "connect.h"
#include "diag_cmd.h"
#include "ptp_probe.h"

#define PTP_EVENT_PORT 319
#define PTP_GENERAL_PORT 320
#define PTP_GROUP "224.0.1.129"
#define PTP_ETHERTYPE 0x88f7
#define ETH_HEADER_SIZE 14
#define PTP_MIN_HEADER 34
#define PTP_SYNC 0
#define PTP_DELAY_REQ 1
#define PTP_FOLLOW_UP 8
#define PTP_DELAY_RESP 9
#define PTP_ANNOUNCE 11

enum { TAP, EVENT, GENERAL, FD_COUNT };

static const char *TAG = "ptp_s3";
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static ptp_probe_report_t s_report = {.state = PTP_PROBE_LISTENING, .ptp_detected = false};
static ptp_probe_update_cb_t s_update;
static void *s_update_ctx;
static TaskHandle_t s_task;
static const uint8_t s_ptp_multicast[6] = {0x01, 0x1b, 0x19, 0, 0, 0};
static uint8_t s_mac[6];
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

static bool same_master(const uint8_t *source)
{
    return s_report.master_valid && !memcmp(s_report.master_id, source, 8) &&
           s_report.master_port_number == be16(source + 8);
}

static void invalidate_timing_locked(void)
{
    s_report.sample_valid = s_report.offset_valid = s_report.delay_valid = s_report.ptp_time_valid =
        s_report.rate_valid = false;
    s_report.path_delay_ns = s_report.offset_ns = 0;
    s_anchor_us = s_anchor_ptp_ns = s_last_sync_us = 0;
    s_have_sync = s_have_follow = s_have_delay = false;
    s_report.state = PTP_PROBE_MASTER_OBSERVED;
}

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
    if (!same_master(c.source) || (s_report.gm_valid && memcmp(s_report.gm_id, c.gm, 8)))
        invalidate_timing_locked();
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
    if (out->ptp_time_valid) {
        int64_t elapsed_ns = (esp_timer_get_time() - anchor_us) * 1000;
        if (anchor_ns > INT64_MAX - elapsed_ns)
            out->ptp_time_valid = false;
        else
            out->local_ptp_time_ns = anchor_ns + elapsed_ns;
    }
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

static void reset_observation(connect_context_t ctx, ptp_probe_state_t state, int status)
{
    s_last_announce_us = s_last_sync_us = s_last_rx_us = 0;
    s_domain_selected = false;
    s_have_sync = s_have_follow = s_have_delay = false;
    memset(s_candidates, 0, sizeof(s_candidates));
    portENTER_CRITICAL(&s_lock);
    s_anchor_us = s_anchor_ptp_ns = 0;
    s_report = (ptp_probe_report_t){
        .address_id = ctx.ipv4_id,
        .link_id = ctx.ipv4_id ? 0 : ctx.link_id,
        .state = state,
        .status_code = status,
        .daemon_started = true,
        .uptime_s = (uint32_t)(esp_timer_get_time() / 1000000),
        .timestamp_mode = "software/receive-task",
        .sync_count = s_report.sync_count,
        .follow_up_count = s_report.follow_up_count,
        .announce_count = s_report.announce_count,
        .delay_req_count = s_report.delay_req_count,
        .delay_resp_count = s_report.delay_resp_count,
    };
    memcpy(s_report.local_id, s_local_id, sizeof(s_local_id));
    portEXIT_CRITICAL(&s_lock);
    publish();
}

static bool parse_ptp(const uint8_t *p, size_t n, int64_t rx_us, connect_context_t ctx, bool l2)
{
    if (l2) {
        if (n < ETH_HEADER_SIZE || be16(p + 12) != PTP_ETHERTYPE ||
            (memcmp(p, s_ptp_multicast, 6) && memcmp(p, s_mac, 6)) || !memcmp(p + 6, s_mac, 6))
            return false;
        p += ETH_HEADER_SIZE;
        n -= ETH_HEADER_SIZE;
    }
    if (n < PTP_MIN_HEADER || (p[1] & 0x0f) != 2) return false;
    uint16_t len = be16(p + 2);
    if (len < PTP_MIN_HEADER || len > n) return false;
    uint8_t type = p[0] & 0x0f;
    uint8_t domain = p[4];
    uint16_t seq = be16(p + 30);
    const uint8_t *src = p + 20;
    if (s_domain_selected && (l2 != (s_report.link_id != 0) || domain != s_selected_domain || (p[0] >> 4)))
        return true;
    if ((p[0] >> 4) != 0) {
        portENTER_CRITICAL(&s_lock);
        s_report.link_id = l2 ? ctx.link_id : 0;
        s_report.address_id = l2 ? 0 : ctx.ipv4_id;
        s_report.domain = domain;
        s_report.transport_specific = p[0] >> 4;
        s_report.state = PTP_PROBE_ERROR;
        s_report.status_code = ESP_ERR_NOT_SUPPORTED;
        portEXIT_CRITICAL(&s_lock);
        publish();
        return true;
    }
    int64_t origin_ns = 0;
    if (type == PTP_SYNC) {
        if (len < 44 || (!(p[6] & 2) && !timestamp_ns(p + 34, &origin_ns))) return false;
        if (s_report.announce_valid && !same_master(src)) return true;
    } else if (type == PTP_ANNOUNCE) {
        if (len < 64) return false;
    } else if (!s_domain_selected) {
        return true;
    }
    if (!s_domain_selected) {
        s_selected_domain = domain;
        s_domain_selected = true;
        s_last_announce_us = rx_us; // Give a Sync-first master one Announce timeout.
        portENTER_CRITICAL(&s_lock);
        s_report.link_id = l2 ? ctx.link_id : 0;
        s_report.address_id = l2 ? 0 : ctx.ipv4_id;
        portEXIT_CRITICAL(&s_lock);
    }
    s_last_rx_us = rx_us;
    if (type == PTP_SYNC) {
        portENTER_CRITICAL(&s_lock);
        if (!same_master(src)) invalidate_timing_locked();
        s_have_follow = false;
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
        if (!s_have_sync || s_have_follow || seq != s_sync_seq || memcmp(src, s_sync_source, 10))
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
    } else if (type == PTP_ANNOUNCE) {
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
                bool comparable = s_anchor_us && delta_us >= 1000000 &&
                                  s_anchor_ptp_ns <= INT64_MAX - delta_us * 1000;
                if (comparable) offset = new_anchor_ns - (s_anchor_ptp_ns + delta_us * 1000);
                bool have_offset = comparable && offset < 1000000000LL && offset > -1000000000LL;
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

static void close_fd(int *fd)
{
    if (*fd >= 0) close(*fd);
    *fd = -1;
}

static void close_udp(int *fds)
{
    close_fd(&fds[EVENT]);
    close_fd(&fds[GENERAL]);
}

static void update_context(int *fds, connect_context_t prev, connect_context_t ctx)
{
    bool new_link = ctx.link_id != prev.link_id;
    if (new_link) close_fd(&fds[TAP]);
    close_udp(fds);
    if (new_link || !s_domain_selected || !s_report.link_id)
        reset_observation(ctx, PTP_PROBE_LISTENING, 0);
}

static void expire_observation(connect_context_t ctx, int64_t now)
{
    if (s_domain_selected && now - s_last_announce_us > 5000000)
        reset_observation(ctx, PTP_PROBE_STALE, 0);
}

static int open_ptp_tap(void)
{
    int fd = open(L2TAP_VFS_DEFAULT_PATH, O_RDWR | O_NONBLOCK);
    if (fd < 0) return -1;
    uint16_t type = PTP_ETHERTYPE;
    if (ioctl(fd, L2TAP_S_INTF_DEVICE, "ETH_DEF") < 0 || ioctl(fd, L2TAP_S_RCV_FILTER, &type) < 0) {
        int err = errno;
        close(fd);
        errno = err;
        return -1;
    }
    return fd;
}

static int open_ptp_socket(uint16_t port, struct in_addr local)
{
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) return -1;
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    struct sockaddr_in addr = {
        .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_ANY)};
    struct ip_mreq mreq = {.imr_multiaddr.s_addr = inet_addr(PTP_GROUP), .imr_interface = local};
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0) {
        int err = errno;
        close(fd);
        errno = err;
        return -1;
    }
    return fd;
}

static int open_udp(int *fds)
{
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("ETH_DEF");
    esp_netif_ip_info_t ip = {0};
    if (!netif || esp_netif_get_ip_info(netif, &ip) != ESP_OK || !ip.ip.addr) return EADDRNOTAVAIL;
    struct in_addr local = {.s_addr = ip.ip.addr};
    fds[EVENT] = open_ptp_socket(PTP_EVENT_PORT, local);
    if (fds[EVENT] < 0) return errno;
    fds[GENERAL] = open_ptp_socket(PTP_GENERAL_PORT, local);
    if (fds[GENERAL] >= 0) return 0;
    int err = errno;
    close_udp(fds);
    return err;
}

static void send_delay_req(int fd)
{
    if (!s_have_sync || !s_have_follow || s_sync_seq != s_follow_seq ||
        esp_timer_get_time() - s_sync_rx_us >= 5000000)
        return;
    uint8_t frame[60] = {0}; // Minimum Ethernet frame without FCS.
    uint8_t *msg = frame + ETH_HEADER_SIZE;
    msg[0] = PTP_DELAY_REQ;
    msg[1] = 2;
    msg[2] = 0;
    msg[3] = 44;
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
    memcpy(frame, s_ptp_multicast, 6);
    memcpy(frame + 6, s_mac, 6);
    frame[12] = PTP_ETHERTYPE >> 8;
    frame[13] = PTP_ETHERTYPE & 0xff;
    s_delay_tx_us = esp_timer_get_time();
    s_have_delay = s_report.link_id ? write(fd, frame, sizeof(frame)) == sizeof(frame)
                                    : sendto(fd, msg, 44, 0, (struct sockaddr *)&dst, sizeof(dst)) == 44;
    if (!s_have_delay) {
        ESP_LOGW(TAG, "Delay_Req failed: %d", errno);
        return;
    }
    s_pending_sync_rx_us = s_sync_rx_us;
    s_pending_sync_ns = s_follow_ns;
    s_pending_domain = s_sync_domain;
    memcpy(s_pending_source, s_sync_source, 10);
    s_pending_delay_seq = seq;
    portENTER_CRITICAL(&s_lock);
    s_report.delay_req_count++;
    portEXIT_CRITICAL(&s_lock);
    publish();
}

static void ptp_task(void *arg)
{
    int fds[FD_COUNT] = {-1, -1, -1};
    int64_t last_req_us = 0, last_tick_us = 0, retry_us = 0;
    connect_context_t prev = {0};
    for (;;) {
        connect_context_t ctx = connect_snapshot(NULL, NULL);
        if (ctx.link_id != prev.link_id || ctx.ipv4_id != prev.ipv4_id) {
            update_context(fds, prev, ctx);
            prev = ctx;
            retry_us = 0;
        }
        if (!ctx.link_id) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        if ((fds[TAP] < 0 || (ctx.ipv4_id && fds[EVENT] < 0)) && esp_timer_get_time() >= retry_us) {
            int tap_err = 0, udp_err = 0;
            if (fds[TAP] < 0 && (fds[TAP] = open_ptp_tap()) < 0) tap_err = errno;
            if (ctx.ipv4_id && fds[EVENT] < 0) udp_err = open_udp(fds);
            if (tap_err || udp_err) {
                ESP_LOGW(TAG, "PTP setup failed (tap=%d, UDP=%d)", tap_err, udp_err);
                if (!s_domain_selected)
                    reset_observation(ctx, PTP_PROBE_ERROR, tap_err ? tap_err : udp_err);
                retry_us = esp_timer_get_time() + 1000000;
            } else {
                if (retry_us && !s_domain_selected) reset_observation(ctx, PTP_PROBE_LISTENING, 0);
                retry_us = 0;
            }
        }
        fd_set rfds;
        FD_ZERO(&rfds);
        int maxfd = -1;
        for (int i = 0; i < FD_COUNT; ++i) {
            if (fds[i] < 0) continue;
            FD_SET(fds[i], &rfds);
            if (fds[i] > maxfd) maxfd = fds[i];
        }
        if (maxfd < 0) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
            continue;
        }
        struct timeval tv = {.tv_usec = 100000};
        int ready = select(maxfd + 1, &rfds, NULL, NULL, &tv);
        if (ready < 0 && errno != EINTR) {
            int err = errno;
            close_fd(&fds[TAP]);
            close_udp(fds);
            reset_observation(ctx, PTP_PROBE_ERROR, err);
            retry_us = esp_timer_get_time() + 1000000;
            continue;
        }
        connect_context_t current = connect_snapshot(NULL, NULL);
        if (current.link_id != ctx.link_id || current.ipv4_id != ctx.ipv4_id) continue;
        expire_observation(ctx, esp_timer_get_time());
        if (ready > 0) {
            for (int i = 0; i < FD_COUNT; ++i) {
                int fd = fds[i];
                if (fd < 0 || !FD_ISSET(fd, &rfds)) continue;
                uint8_t packet[ETH_HEADER_SIZE + 256];
                ssize_t n = read(fd, packet, i == TAP ? sizeof(packet) : 256);
                if (n > 0) {
                    parse_ptp(packet, (size_t)n, esp_timer_get_time(), ctx, i == TAP);
                } else if (n < 0 && errno != EINTR && errno != EAGAIN) {
                    int err = errno;
                    if (i == TAP)
                        close_fd(&fds[TAP]);
                    else
                        close_udp(fds);
                    if (!s_domain_selected || (i == TAP) == (s_report.link_id != 0))
                        reset_observation(ctx, PTP_PROBE_ERROR, err);
                    retry_us = esp_timer_get_time() + 1000000;
                }
            }
        }
        int64_t now = esp_timer_get_time();
        if (atomic_exchange(&s_run_now, false)) last_req_us = now - 1000000;
        if (s_have_follow && now - last_req_us >= 1000000) {
            send_delay_req(fds[s_report.link_id ? TAP : EVENT]);
            last_req_us = now;
        }
        if (now - last_tick_us >= 1000000) {
            portENTER_CRITICAL(&s_lock);
            s_report.uptime_s = (uint32_t)(now / 1000000);
            if (s_report.ptp_detected) {
                s_report.last_rx_age_ms = (uint32_t)((now - s_last_rx_us) / 1000);
                if (s_last_sync_us && now - s_last_sync_us > 5000000) invalidate_timing_locked();
            }
            portEXIT_CRITICAL(&s_lock);
            publish();
            last_tick_us = now;
        }
    }
}

static void on_connect(connect_event_t event, void *ctx)
{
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
    if (!netif || esp_netif_get_mac(netif, s_mac) != ESP_OK) return ESP_ERR_INVALID_STATE;
    memcpy(s_local_id, s_mac, 3);
    s_local_id[0] ^= 2;
    s_local_id[3] = 0xff;
    s_local_id[4] = 0xfe;
    memcpy(s_local_id + 5, s_mac + 3, 3);
    reset_observation((connect_context_t){0}, PTP_PROBE_LISTENING, 0);
    esp_err_t err = connect_register_event_cb(on_connect, NULL);
    if (err != ESP_OK) return err;
    if (xTaskCreate(ptp_task, "ptp_s3", 6144, NULL, 5, &s_task) != pdPASS) return ESP_ERR_NO_MEM;
    diag_cmd_register("ptp", "PTP packet diagnostic", cmd_trigger, NULL);
    return ESP_OK;
}
