#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_eth.h"
#include "esp_eth_mac.h"
#include "esp_netif.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CAPTURE_PREFIX_SIZE 384
#define CAPTURE_QUEUE_DEPTH 32

typedef enum {
    CAPTURE_DIRECTION_RX = 0,
    CAPTURE_DIRECTION_TX = 1,
} capture_direction_t;

typedef struct {
    uint64_t timestamp_us; /* esp_timer_get_time(): microseconds since boot */
    uint32_t sequence;      /* assigned when observed, before queue overflow */
    uint32_t original_len;  /* Ethernet driver frame length; FCS is not included */
    uint16_t captured_len;
    uint8_t direction;
    bool truncated;
    uint8_t bytes[CAPTURE_PREFIX_SIZE];
} capture_record_t;

typedef struct {
    uint32_t session_id;
    bool active;
    uint32_t observed;
    uint32_t queued;
    uint32_t overflow_dropped;
    uint32_t transmitted;         /* successfully submitted to BLE API, not app-acked */
    uint32_t transport_discarded; /* removed after a failed BLE submission or stop */
    uint16_t queue_depth;
    uint16_t queue_capacity;
} capture_status_t;

/* Install after esp_netif_attach() and before Ethernet is started. */
esp_err_t capture_init(esp_eth_handle_t eth, esp_netif_t *netif, esp_eth_mac_t *mac);

/* A session can start only while a secured capture transport is ready. */
esp_err_t capture_start_session(void);
void capture_stop_session(void);
esp_err_t capture_copy_status(capture_status_t *status);

/* BLE transport adapter. max_payload_bytes is the negotiated ATT notification payload. */
void capture_transport_set_ready(bool ready, uint32_t max_payload_bytes);
bool capture_dequeue(capture_record_t *record, uint32_t *session_id);
bool capture_session_active(uint32_t session_id);
void capture_account_batch(uint32_t session_id, uint32_t count, bool success);

#ifdef __cplusplus
}
#endif
