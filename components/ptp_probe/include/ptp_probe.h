#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PTP_PROBE_LISTENING,
    PTP_PROBE_MASTER_OBSERVED,
    PTP_PROBE_SYNC_SEEN,
    PTP_PROBE_ESTIMATING,
    PTP_PROBE_STALE,
    PTP_PROBE_ERROR,
} ptp_probe_state_t;

#pragma pack(push, 1)
typedef struct {
    uint32_t uptime_s;
    bool hw_clock_backend;
    bool daemon_started;
    bool ptp_detected;
    uint8_t btc_id[8];
    uint8_t btc_priority1;
    int64_t path_delay_ns;
    int64_t local_ptp_time_ns;
    uint32_t address_id;
    uint32_t link_id; // S3 observation context
    ptp_probe_state_t state;
    int32_t status_code;
    bool sample_valid;
    bool offset_valid;
    bool delay_valid;
    bool rate_valid;
    bool ptp_time_valid;
    bool master_valid;
    bool gm_valid;
    bool announce_valid;
    bool observed_best;
    uint8_t local_id[8];
    uint8_t master_id[8];
    uint16_t master_port_number;
    uint8_t gm_id[8];
    uint8_t domain;
    uint8_t transport_specific;
    uint32_t sync_count;
    uint32_t follow_up_count;
    uint32_t delay_req_count;
    uint32_t delay_resp_count;
    uint32_t announce_count;
    uint32_t last_rx_age_ms;
    int64_t offset_ns; // S3: residual from the previous software PTP anchor; valid only when offset_valid
    int32_t rate_ppb;
    uint8_t priority1;
    uint8_t priority2;
    uint8_t clock_class;
    uint8_t clock_accuracy;
    uint16_t offset_scaled_log_variance;
    uint16_t steps_removed;
    int16_t utc_offset;
    bool time_traceable;
    bool frequency_traceable;
    bool ptp_timescale;
    char timestamp_mode[24];
} ptp_probe_report_t;
#pragma pack(pop)

typedef void (*ptp_probe_update_cb_t)(void *ctx);
esp_err_t ptp_probe_get_report(ptp_probe_report_t *out);
void ptp_probe_register_update_cb(ptp_probe_update_cb_t cb, void *ctx);
esp_err_t ptp_probe_start(bool use_software_clock);

#ifdef __cplusplus
}
#endif
