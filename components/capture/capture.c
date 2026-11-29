#include <string.h>

#include "capture.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#if CONFIG_ESP_NETIF_L2_TAP
#include "esp_vfs_l2tap.h"
#endif
#include "diag_cmd.h"

#define CAPTURE_TAG "capture"

static capture_record_t s_queue[CAPTURE_QUEUE_DEPTH];
static size_t s_head;
static size_t s_count;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_initialized;
static bool s_active;
static bool s_transport_ready;
static uint32_t s_session_id;
static uint32_t s_next_sequence;
static capture_status_t s_status;
static esp_err_t (*s_original_transmit)(esp_eth_mac_t *mac, uint8_t *buf, uint32_t length);

static void capture_observe(const uint8_t *buffer, uint32_t length, capture_direction_t direction,
                            uint64_t timestamp_us, bool tx_success)
{
    if (direction == CAPTURE_DIRECTION_TX && !tx_success) {
        return;
    }

    portENTER_CRITICAL(&s_lock);
    if (!s_active) {
        portEXIT_CRITICAL(&s_lock);
        return;
    }

    uint32_t sequence = s_next_sequence++;
    s_status.observed++;
    if (s_count == CAPTURE_QUEUE_DEPTH) {
        s_status.overflow_dropped++;
        portEXIT_CRITICAL(&s_lock);
        return;
    }

    size_t tail = (s_head + s_count) % CAPTURE_QUEUE_DEPTH;
    capture_record_t *record = &s_queue[tail];
    record->timestamp_us = timestamp_us;
    record->sequence = sequence;
    record->original_len = length;
    record->captured_len = length < CAPTURE_PREFIX_SIZE ? (uint16_t)length : CAPTURE_PREFIX_SIZE;
    record->direction = (uint8_t)direction;
    record->truncated = length > CAPTURE_PREFIX_SIZE;
    memcpy(record->bytes, buffer, record->captured_len);
    s_count++;
    s_status.queued++;
    s_status.queue_depth = (uint16_t)s_count;
    portEXIT_CRITICAL(&s_lock);
}

static esp_err_t capture_input_path(esp_eth_handle_t eth, uint8_t *buffer, uint32_t length,
                                   void *priv, void *info)
{
    capture_observe(buffer, length, CAPTURE_DIRECTION_RX, (uint64_t)esp_timer_get_time(), true);

    size_t frame_length = length;
#if CONFIG_ESP_NETIF_L2_TAP
    esp_err_t ret = esp_vfs_l2tap_eth_filter_frame(eth, buffer, &frame_length, info);
    if (frame_length == 0) {
        return ret;
    }
#endif
    return esp_netif_receive((esp_netif_t *)priv, buffer, frame_length, NULL);
}

static esp_err_t capture_transmit(esp_eth_mac_t *mac, uint8_t *buffer, uint32_t length)
{
    uint64_t timestamp_us = (uint64_t)esp_timer_get_time();
    uint32_t session_id = 0;
    portENTER_CRITICAL(&s_lock);
    if (s_active) {
        session_id = s_session_id;
    }
    portEXIT_CRITICAL(&s_lock);

    esp_err_t result = s_original_transmit(mac, buffer, length);
    if (result == ESP_OK && session_id != 0) {
        portENTER_CRITICAL(&s_lock);
        if (s_active && s_session_id == session_id) {
            uint32_t sequence = s_next_sequence++;
            s_status.observed++;
            if (s_count == CAPTURE_QUEUE_DEPTH) {
                s_status.overflow_dropped++;
            } else {
                size_t tail = (s_head + s_count) % CAPTURE_QUEUE_DEPTH;
                capture_record_t *record = &s_queue[tail];
                record->timestamp_us = timestamp_us;
                record->sequence = sequence;
                record->original_len = length;
                record->captured_len = length < CAPTURE_PREFIX_SIZE ? (uint16_t)length : CAPTURE_PREFIX_SIZE;
                record->direction = CAPTURE_DIRECTION_TX;
                record->truncated = length > CAPTURE_PREFIX_SIZE;
                memcpy(record->bytes, buffer, record->captured_len);
                s_count++;
                s_status.queued++;
                s_status.queue_depth = (uint16_t)s_count;
            }
        }
        portEXIT_CRITICAL(&s_lock);
    }
    return result;
}

static void start_command(void *ctx)
{
    esp_err_t err = capture_start_session();
    if (err != ESP_OK) {
        ESP_LOGW(CAPTURE_TAG, "start rejected: %s", esp_err_to_name(err));
    }
}

static void stop_command(void *ctx)
{
    capture_stop_session();
}

esp_err_t capture_init(esp_eth_handle_t eth, esp_netif_t *netif, esp_eth_mac_t *mac)
{
    if (!eth || !netif || !mac || !mac->transmit) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    s_original_transmit = mac->transmit;
    /* W5500 uses MAC transmit; leave control-frame path untouched. */
    mac->transmit = capture_transmit;

    esp_err_t err = esp_eth_update_input_path_info(eth, capture_input_path, netif);
    if (err != ESP_OK) {
        mac->transmit = s_original_transmit;
        return err;
    }
    err = diag_cmd_register("capture_start", "Start packet capture stream", start_command, NULL);
    if (err != ESP_OK) {
        return err;
    }
    err = diag_cmd_register("capture_stop", "Stop packet capture stream", stop_command, NULL);
    if (err != ESP_OK) {
        (void)diag_cmd_unregister("capture_start");
        return err;
    }
    s_initialized = true;
    ESP_LOGI(CAPTURE_TAG, "RX/TX prefix capture initialized (max %u bytes)", CAPTURE_PREFIX_SIZE);
    return ESP_OK;
}

esp_err_t capture_start_session(void)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    portENTER_CRITICAL(&s_lock);
    if (!s_transport_ready) {
        portEXIT_CRITICAL(&s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    if (s_active) { portEXIT_CRITICAL(&s_lock); return ESP_OK; }
    s_head = 0;
    s_count = 0;
    s_session_id++;
    if (s_session_id == 0) s_session_id++;
    s_next_sequence = 0;
    memset(&s_status, 0, sizeof(s_status));
    s_status.session_id = s_session_id;
    s_status.active = true;
    s_status.queue_capacity = (uint16_t)CAPTURE_QUEUE_DEPTH;
    s_active = true;
    portEXIT_CRITICAL(&s_lock);
    ESP_LOGI(CAPTURE_TAG, "capture session %u started", s_session_id);
    return ESP_OK;
}

void capture_stop_session(void)
{
    portENTER_CRITICAL(&s_lock);
    if (s_active) {
        s_status.transport_discarded += s_count;
        s_head = 0;
        s_count = 0;
        s_status.queue_depth = 0;
        s_active = false;
        s_status.active = false;
    }
    portEXIT_CRITICAL(&s_lock);
}

esp_err_t capture_copy_status(capture_status_t *status)
{
    if (!status) return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&s_lock);
    *status = s_status;
    status->active = s_active;
    status->queue_depth = s_count;
    status->queue_capacity = (uint16_t)CAPTURE_QUEUE_DEPTH;
    portEXIT_CRITICAL(&s_lock);
    return ESP_OK;
}

void capture_transport_set_ready(bool ready, uint32_t max_payload_bytes)
{
    portENTER_CRITICAL(&s_lock);
    s_transport_ready = ready && max_payload_bytes > 0;
    if (!s_transport_ready && s_active) {
        s_status.transport_discarded += s_count;
        s_head = 0;
        s_count = 0;
        s_status.queue_depth = 0;
        s_active = false;
        s_status.active = false;
    }
    portEXIT_CRITICAL(&s_lock);
}

bool capture_dequeue(capture_record_t *record, uint32_t *session_id)
{
    if (!record || !session_id) return false;
    portENTER_CRITICAL(&s_lock);
    if (!s_active || !s_transport_ready || s_count == 0) {
        portEXIT_CRITICAL(&s_lock);
        return false;
    }
    *record = s_queue[s_head];
    *session_id = s_session_id;
    s_head = (s_head + 1) % CAPTURE_QUEUE_DEPTH;
    s_count--;
    s_status.queue_depth = (uint16_t)s_count;
    portEXIT_CRITICAL(&s_lock);
    return true;
}

bool capture_session_active(uint32_t session_id)
{
    portENTER_CRITICAL(&s_lock);
    bool active = s_active && s_transport_ready && s_session_id == session_id;
    portEXIT_CRITICAL(&s_lock);
    return active;
}

void capture_account_batch(uint32_t session_id, uint32_t count, bool success)
{
    portENTER_CRITICAL(&s_lock);
    if (s_session_id == session_id) {
        if (success) s_status.transmitted += count;
        else s_status.transport_discarded += count;
    }
    portEXIT_CRITICAL(&s_lock);
}
