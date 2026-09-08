#include <string.h>
#include <stdlib.h>
#include <inttypes.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "esp_rom_sys.h" // esp_rom_delay_us
#include "lwip/prot/ethernet.h"
#include "esp_vfs_l2tap.h"
#include "rfc2544_engine.h"
#include "rfc2544_proto.h"
#include "oam.h"
#include "oam_proto.h"


static const char *TAG = "rfc2544/engine";

static const uint8_t BCAST_MAC[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };

_Static_assert(sizeof(struct eth_hdr) == 14, "unexpected eth_hdr layout");

static int s_fd_tx = -1;
static int s_fd_rx = -1;
static int s_fd_oam_rx = -1;

static uint8_t s_our_mac[6];

// Current-trial state for the RX collector task. s_cur_slots is set
// (non-NULL) by the trial-running task right before it starts
// sending, and cleared back to NULL after the grace period ends --
// the RX task only ever reads it and, within a slot, only ever
// writes .received/.rtt_ms (the trial-running task is the only
// writer of .tx_time_us, before that slot's frame goes out), so
// there's no shared-write race and no lock, same pattern as
// netdiag_report_t.
typedef struct {
    volatile int64_t tx_time_us;
    volatile bool received;
    volatile float rtt_ms;
} slot_t;

static volatile uint32_t s_cur_run_id;
static volatile uint32_t s_cur_count;
static slot_t *volatile s_cur_slots;

static void rx_task(void *arg)
{
    uint8_t buf[1600];

    for (;;) {
        bool did_work = false;

        /*
         * OAM RX
         */
        int n = read(s_fd_oam_rx, buf, sizeof(buf));

        if (n > 0) {
            did_work = true;

            if (n >= (int)sizeof(struct eth_hdr)) {
                rfc2544_oam_handle_rx(buf, n);
            }
        }

        /*
         * RFC2544 RX
         */
        n = read(s_fd_rx, buf, sizeof(buf));

        if (n > 0) {
            did_work = true;

            if (n >= (int)(
                    sizeof(struct eth_hdr) +
                    sizeof(rfc2544_test_frame_hdr_t))) {

                const rfc2544_test_frame_hdr_t *hdr =
                    (const rfc2544_test_frame_hdr_t *)(
                        buf + sizeof(struct eth_hdr));

                slot_t *slots = s_cur_slots;

                if (slots &&
                    hdr->run_id == s_cur_run_id &&
                    hdr->seq < s_cur_count) {

                    int64_t now = esp_timer_get_time();

                    slots[hdr->seq].rtt_ms =
                        (float)((now -
                                 slots[hdr->seq].tx_time_us) /
                                1000.0);

                    slots[hdr->seq].received = true;
                }
            }
        }

        /*
         * Both descriptors are non-blocking. Don't spin at 100% CPU
         * when neither has a frame.
         */
        if (!did_work) {
            vTaskDelay(pdMS_TO_TICKS(1));
        }
    }
}

esp_err_t rfc2544_engine_start(esp_eth_handle_t eth_handle)
{
    ESP_ERROR_CHECK(
        esp_eth_ioctl(eth_handle, ETH_CMD_G_MAC_ADDR, s_our_mac));

    /*
     * RFC2544 RX
     */
    s_fd_rx = open(L2TAP_VFS_DEFAULT_PATH, O_RDWR | O_NONBLOCK);
    if (s_fd_rx < 0) {
        ESP_LOGE(TAG, "L2TAP open (RFC2544 RX) failed: %s",
                 strerror(errno));
        return ESP_FAIL;
    }

    if (ioctl(s_fd_rx, L2TAP_S_INTF_DEVICE, "ETH_DEF") < 0) {
        ESP_LOGE(TAG, "L2TAP bind (RFC2544 RX) failed: %s",
                 strerror(errno));
        close(s_fd_rx);
        s_fd_rx = -1;
        return ESP_FAIL;
    }

    uint16_t rfc2544_filter = RFC2544_ETHERTYPE;

    if (ioctl(s_fd_rx, L2TAP_S_RCV_FILTER, &rfc2544_filter) < 0) {
        ESP_LOGE(TAG, "L2TAP RFC2544 filter failed: %s",
                 strerror(errno));
        close(s_fd_rx);
        s_fd_rx = -1;
        return ESP_FAIL;
    }

    /*
     * OAM RX
     */
    s_fd_oam_rx = open(L2TAP_VFS_DEFAULT_PATH, O_RDWR | O_NONBLOCK);
    if (s_fd_oam_rx < 0) {
        ESP_LOGE(TAG, "L2TAP open (OAM RX) failed: %s",
                 strerror(errno));
        close(s_fd_rx);
        s_fd_rx = -1;
        return ESP_FAIL;
    }

    if (ioctl(s_fd_oam_rx, L2TAP_S_INTF_DEVICE, "ETH_DEF") < 0) {
        ESP_LOGE(TAG, "L2TAP bind (OAM RX) failed: %s",
                 strerror(errno));
        close(s_fd_oam_rx);
        close(s_fd_rx);
        s_fd_oam_rx = -1;
        s_fd_rx = -1;
        return ESP_FAIL;
    }

    uint16_t oam_filter = OAM_ETHERTYPE;

    if (ioctl(s_fd_oam_rx, L2TAP_S_RCV_FILTER, &oam_filter) < 0) {
        ESP_LOGE(TAG, "L2TAP OAM filter failed: %s",
                 strerror(errno));
        close(s_fd_oam_rx);
        close(s_fd_rx);
        s_fd_oam_rx = -1;
        s_fd_rx = -1;
        return ESP_FAIL;
    }

    /*
     * TX
     */
    s_fd_tx = open(L2TAP_VFS_DEFAULT_PATH, O_RDWR);
    if (s_fd_tx < 0) {
        ESP_LOGE(TAG, "L2TAP open (TX) failed: %s",
                 strerror(errno));
        close(s_fd_oam_rx);
        close(s_fd_rx);
        s_fd_oam_rx = -1;
        s_fd_rx = -1;
        return ESP_FAIL;
    }

    if (ioctl(s_fd_tx, L2TAP_S_INTF_DEVICE, "ETH_DEF") < 0) {
        ESP_LOGE(TAG, "L2TAP bind (TX) failed: %s",
                 strerror(errno));
        close(s_fd_tx);
        close(s_fd_oam_rx);
        close(s_fd_rx);
        s_fd_tx = -1;
        s_fd_oam_rx = -1;
        s_fd_rx = -1;
        return ESP_FAIL;
    }

    xTaskCreate(rx_task, "rfc2544_rx", 4096, NULL, 6, NULL);

    return ESP_OK;
}

static void build_frame(uint8_t *frame, uint32_t run_id, uint32_t seq)
{
    struct eth_hdr *eh = (struct eth_hdr *)frame;
    memcpy(eh->dest.addr, BCAST_MAC, 6); // broadcast dest -- works whether the DUT's loopback swaps src/dst or not
    memcpy(eh->src.addr, s_our_mac, 6);
    eh->type = htons(RFC2544_ETHERTYPE);

    rfc2544_test_frame_hdr_t *hdr = (rfc2544_test_frame_hdr_t *)(frame + sizeof(struct eth_hdr));
    hdr->run_id = run_id;
    hdr->seq = seq;
    // remaining bytes are left as whatever calloc gave us (zeroed) --
    // RFC2544 doesn't care about payload content, only size/count
}

bool rfc2544_run_trial(const rfc2544_trial_cfg_t *cfg, rfc2544_trial_result_t *out)
{
    if (cfg->frame_count == 0 || cfg->frame_count > RFC2544_MAX_TRIAL_FRAMES) {
        ESP_LOGE(TAG, "trial frame_count %" PRIu32 " out of range (1..%d)",
                 cfg->frame_count, RFC2544_MAX_TRIAL_FRAMES);
        return false;
    }

    // The MAC appends the 4-byte FCS itself -- our buffer (and the
    // L2TAP write) must not include it. Same minimum-frame handling
    // as lldp.c.
    uint16_t wire_len = cfg->frame_size > 4 ? cfg->frame_size - 4 : 0;
    if (wire_len < 60) wire_len = 60;

    slot_t *slots = calloc(cfg->frame_count, sizeof(slot_t));
    uint8_t *frame = calloc(1, wire_len);
    if (!slots || !frame) {
        ESP_LOGE(TAG, "trial: allocation failed (%" PRIu32 " frames)", cfg->frame_count);
        free(slots);
        free(frame);
        return false;
    }

    uint32_t run_id = esp_random();
    s_cur_run_id = run_id;
    s_cur_count = cfg->frame_count;
    s_cur_slots = slots; // RX task starts crediting this trial as of this line

    for (uint32_t seq = 0; seq < cfg->frame_count; seq++) {
        build_frame(frame, run_id, seq);
        slots[seq].tx_time_us = esp_timer_get_time();
        if (write(s_fd_tx, frame, wire_len) < 0) {
            ESP_LOGW(TAG, "trial: TX failed at seq %" PRIu32 ": %s", seq, strerror(errno));
        }

        if (cfg->interframe_gap_us == 0) {
            continue; // back-to-back: no deliberate gap, just loop as fast as write() allows
        } else if (cfg->interframe_gap_us < 1000) {
            esp_rom_delay_us(cfg->interframe_gap_us); // sub-ms gaps: vTaskDelay's tick granularity can't do this
        } else {
            vTaskDelay(pdMS_TO_TICKS(cfg->interframe_gap_us / 1000));
        }
    }
    free(frame);

    vTaskDelay(pdMS_TO_TICKS(cfg->rx_grace_ms));
    s_cur_slots = NULL; // stop crediting further RX to this trial before we read the slots below

    uint32_t received = 0;
    double rtt_sum = 0;
    float rtt_min = 0, rtt_max = 0;
    for (uint32_t i = 0; i < cfg->frame_count; i++) {
        if (!slots[i].received) continue;
        float rtt = slots[i].rtt_ms;
        if (received == 0 || rtt < rtt_min) rtt_min = rtt;
        if (received == 0 || rtt > rtt_max) rtt_max = rtt;
        rtt_sum += rtt;
        received++;
    }
    free(slots);

    *out = (rfc2544_trial_result_t){
        .sent = cfg->frame_count,
        .received = received,
        .loss_pct = (float)((cfg->frame_count - received) * 100.0 / cfg->frame_count),
        .rtt_min_ms = rtt_min,
        .rtt_avg_ms = received ? (float)(rtt_sum / received) : 0,
        .rtt_max_ms = rtt_max,
    };
    return true;
}

double rfc2544_max_fps(uint16_t frame_size, uint32_t line_rate_bps)
{
    double bits_per_frame = (frame_size + 8 /* preamble+SFD */ + 12 /* min IFG */) * 8.0;
    return line_rate_bps / bits_per_frame;
}

bool rfc2544_engine_send_raw(uint16_t ethertype, const uint8_t dest_mac[6],
                              const void *payload, size_t payload_len)
{
    size_t wire_len = sizeof(struct eth_hdr) + payload_len;
    if (wire_len < 60) wire_len = 60;

    uint8_t *frame = calloc(1, wire_len);
    if (!frame) return false;

    struct eth_hdr *eh = (struct eth_hdr *)frame;
    memcpy(eh->dest.addr, dest_mac, 6);
    memcpy(eh->src.addr, s_our_mac, 6);
    eh->type = htons(ethertype);
    memcpy(frame + sizeof(struct eth_hdr), payload, payload_len);

    bool ok = write(s_fd_tx, frame, wire_len) >= 0;
    if (!ok) ESP_LOGW(TAG, "raw send failed: %s", strerror(errno));
    free(frame);
    return ok;
}