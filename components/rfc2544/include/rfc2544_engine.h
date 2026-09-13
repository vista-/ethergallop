#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "esp_eth.h"

#ifdef __cplusplus
extern "C" {
#endif

// Caps the per-trial tx-timestamp table (one slot_t per frame, see
// rfc2544_engine.c) so a mis-set frame_count can't run away with heap.
#define RFC2544_MAX_TRIAL_FRAMES 20000

typedef struct {
    uint32_t frame_count;       // frames to send this trial
    uint16_t frame_size;        // on-wire size incl. 4-byte FCS (64..1518, standard range)
    uint32_t interframe_gap_us; // spacing between sends; 0 = back-to-back (best-effort minimum IFG)
    uint32_t rx_grace_ms;       // how long to keep listening after the last frame for stragglers
} rfc2544_trial_cfg_t;

typedef struct {
    uint32_t sent, received;
    float loss_pct;
    float rtt_min_ms, rtt_avg_ms, rtt_max_ms;
} rfc2544_trial_result_t;

/**
 * Opens the L2TAP TX/RX file descriptors (same mechanism lldp.c uses
 * for raw frame RX/TX) and starts the background RX collector task.
 * Call once, before any trials.
 */
esp_err_t rfc2544_engine_start(esp_eth_handle_t eth_handle);

/**
 * Runs one trial: sends cfg->frame_count frames of cfg->frame_size
 * bytes, cfg->interframe_gap_us apart, then waits cfg->rx_grace_ms
 * for stragglers before returning stats. Blocks for roughly
 * frame_count * interframe_gap_us + rx_grace_ms. Every subtest
 * (probe, throughput, latency, frame loss, back-to-back) is just
 * this call with different parameters and, for throughput/
 * back-to-back, a search loop wrapped around it.
 */
bool rfc2544_run_trial(const rfc2544_trial_cfg_t *cfg, rfc2544_trial_result_t *out);

/**
 * RFC2544's own theoretical max frame rate for a given frame size
 * and line rate: line_rate_bps / ((frame_size + preamble/SFD(8) +
 * min IFG(12)) * 8). Used to turn "% of line rate" into a concrete
 * frames/sec pacing target.
 */
double rfc2544_max_fps(uint16_t frame_size, uint32_t line_rate_bps);

/**
 * Sends one raw Ethernet frame from this device's MAC to dest_mac
 * with the given ethertype and payload, padded up to the Ethernet
 * minimum. For one-off control frames (e.g. an OAM PDU) that aren't
 * part of a measured trial -- rfc2544_run_trial() owns the
 * TX/RX/measurement path for actual test traffic.
 */
bool rfc2544_engine_send_raw(uint16_t ethertype, const uint8_t dest_mac[6],
                              const void *payload, size_t payload_len);

#ifdef __cplusplus
}
#endif
