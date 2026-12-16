#include "capture_stream.h"
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "host/ble_gatt.h"
#include "os/os_mbuf.h"

#define CAPTURE_FRAGMENT_HEADER_SIZE 16
#define CAPTURE_BATCH_MAX 1024
#define CAPTURE_COLLECTION_MS 20

static void put_u16_le(uint8_t *dst, uint16_t value)
{
    dst[0] = (uint8_t)value;
    dst[1] = (uint8_t)(value >> 8);
}

static void put_u32_le(uint8_t *dst, uint32_t value)
{
    dst[0] = (uint8_t)value;
    dst[1] = (uint8_t)(value >> 8);
    dst[2] = (uint8_t)(value >> 16);
    dst[3] = (uint8_t)(value >> 24);
}

static void put_u64_le(uint8_t *dst, uint64_t value)
{
    for (unsigned i = 0; i < 8; i++) dst[i] = (uint8_t)(value >> (i * 8));
}

static size_t encode_capture_record(uint8_t *dst, const capture_record_t *record)
{
    put_u32_le(dst, record->sequence);
    put_u64_le(dst + 4, record->timestamp_us);
    uint32_t original_len = record->original_len;
    put_u16_le(dst + 12, original_len > UINT16_MAX ? UINT16_MAX :
               (uint16_t)original_len);
    put_u16_le(dst + 14, record->captured_len);
    dst[16] = record->direction;
    dst[17] = record->truncated ? 1 : 0;
    memcpy(dst + 18, record->bytes, record->captured_len);
    return (size_t)18 + record->captured_len;
}

static int capture_notify_fragment(uint16_t handle, uint16_t conn_handle, uint32_t generation,
                                   uint32_t session, uint32_t batch_sequence,
                                   const uint8_t *batch, uint16_t total_len,
                                   uint16_t offset, uint16_t payload_len)
{
    if (!capture_link_still_valid(conn_handle, generation, session)) return BLE_HS_ENOTCONN;
    /* Single capture worker owns this scratch buffer; the helper is not reentrant. */
    static uint8_t frame[517];
    frame[0] = 1;
    frame[1] = (offset == 0 ? 1 : 0) |
               ((uint32_t)offset + payload_len == total_len ? 2 : 0);
    put_u32_le(frame + 2, session);
    put_u32_le(frame + 6, batch_sequence);
    put_u16_le(frame + 10, offset);
    put_u16_le(frame + 12, total_len);
    put_u16_le(frame + 14, 0);
    memcpy(frame + CAPTURE_FRAGMENT_HEADER_SIZE, batch + offset, payload_len);
    struct os_mbuf *om = ble_hs_mbuf_from_flat(frame,
        (uint16_t)(CAPTURE_FRAGMENT_HEADER_SIZE + payload_len));
    if (!om) return BLE_HS_ENOMEM;
    return ble_gatts_notify_custom(conn_handle, handle, om);
}

static void capture_delay_ms(uint32_t ms)
{
    // At 100 Hz, sub-10 ms waits round down and leave the task runnable.
    TickType_t ticks = pdMS_TO_TICKS(ms);
    vTaskDelay(ticks ? ticks : 1);
}

void capture_stream_task(void *arg)
{
    const uint16_t *value_handle = arg;
    uint32_t previous_session = 0, next_sequence = 0;
    /* These fixed buffers live in BSS to keep worker stack use predictable. */
    static capture_record_t pending_record;
    static capture_record_t record;
    static uint8_t batch[CAPTURE_BATCH_MAX];
    uint32_t pending_session = 0;
    bool have_pending = false;
    for (;;) {
        uint16_t conn_handle = BLE_HS_CONN_HANDLE_NONE;
        uint16_t mtu = 0;
        uint32_t generation = 0;
        bool ready = capture_link_snapshot(&conn_handle, &generation, &mtu) && mtu > 3;
        uint32_t max_payload = ready ? (uint32_t)mtu - 3 : 0;
        if (!ready) {
            if (have_pending) {
                capture_account_batch(pending_session, 1, false);
                have_pending = false;
            }
            capture_delay_ms(50);
            continue;
        }

        uint32_t session = 0;
        if (!have_pending) {
            if (!capture_dequeue(&pending_record, &session)) {
                capture_delay_ms(5);
                continue;
            }
            pending_session = session;
            have_pending = true;
        }
        session = pending_session;
        if (!capture_session_active(session) ||
            !capture_link_still_valid(conn_handle, generation, session)) {
            capture_account_batch(session, 1, false);
            have_pending = false;
            continue;
        }

        size_t batch_len = 0;
        uint32_t record_count = 0;
        TickType_t collect_started = xTaskGetTickCount();
        for (;;) {
            uint32_t record_session;
            if (have_pending) {
                record = pending_record;
                record_session = pending_session;
                have_pending = false;
            } else if (!capture_dequeue(&record, &record_session)) {
                TickType_t now = xTaskGetTickCount();
                if (record_count && now - collect_started < pdMS_TO_TICKS(CAPTURE_COLLECTION_MS)) {
                    capture_delay_ms(1);
                    continue;
                }
                break;
            }
            if (record_session != session) {
                pending_record = record;
                pending_session = record_session;
                have_pending = true;
                break;
            }
            if (!capture_session_active(session)) {
                capture_account_batch(session, record_count + 1, false);
                record_count = 0;
                batch_len = 0;
                have_pending = false;
                break;
            }
            size_t encoded_len = 18 + record.captured_len;
            size_t target_len = max_payload > CAPTURE_FRAGMENT_HEADER_SIZE ?
                                max_payload - CAPTURE_FRAGMENT_HEADER_SIZE : 1;
            if (target_len > CAPTURE_BATCH_MAX) target_len = CAPTURE_BATCH_MAX;
            if (record_count && batch_len + encoded_len > target_len) {
                pending_record = record;
                pending_session = record_session;
                have_pending = true;
                break;
            }
            if (encoded_len > sizeof(batch) - batch_len) {
                pending_record = record;
                pending_session = record_session;
                have_pending = true;
                break;
            }
            batch_len += encode_capture_record(batch + batch_len, &record);
            record_count++;
            if (batch_len >= target_len || batch_len >= sizeof(batch)) break;
        }
        if (!record_count) continue;

        if (previous_session != session) {
            previous_session = session;
            next_sequence = 0;
        }
        uint32_t batch_sequence = next_sequence++;
        bool success = true;
        TickType_t batch_started = xTaskGetTickCount();
        uint16_t fragment_capacity = max_payload > CAPTURE_FRAGMENT_HEADER_SIZE ?
                                     (uint16_t)(max_payload - CAPTURE_FRAGMENT_HEADER_SIZE) : 0;
        if (fragment_capacity > 498) fragment_capacity = 498;
        if (!fragment_capacity || batch_len > UINT16_MAX) success = false;
        for (uint16_t offset = 0; success && offset < batch_len;) {
            if (xTaskGetTickCount() - batch_started >= pdMS_TO_TICKS(1000)) {
                success = false;
                break;
            }
            uint16_t fragment_len = (uint16_t)(batch_len - offset);
            if (fragment_len > fragment_capacity) fragment_len = fragment_capacity;
            unsigned retries = 0;
            for (;;) {
                int rc = capture_notify_fragment(*value_handle, conn_handle, generation, session,
                    batch_sequence, batch, (uint16_t)batch_len, offset, fragment_len);
                if (rc == 0) break;
                if ((rc != BLE_HS_ENOMEM && rc != BLE_HS_EAGAIN) || retries >= 10 ||
                    xTaskGetTickCount() - batch_started >= pdMS_TO_TICKS(1000)) {
                    success = false;
                    break;
                }
                retries++;
                capture_delay_ms(5);
            }
            if (success) {
                offset = (uint16_t)(offset + fragment_len);
                vTaskDelay(1);
            }
        }
        capture_account_batch(session, record_count, success);
        if (success) {
            // Successful fragments already blocked for a tick each.
            TickType_t delay = pdMS_TO_TICKS(1);
            if (delay) vTaskDelay(delay);
        } else {
            capture_delay_ms(10);
        }
    }
}

void encode_capture_status(uint8_t *value, const capture_status_t *status)
{
    memset(value, 0, CAPTURE_STATUS_SIZE);
    value[0] = 1;
    value[1] = status->active ? 1 : 0;
    put_u32_le(value + 4, status->session_id);
    put_u32_le(value + 8, status->observed);
    put_u32_le(value + 12, status->queued);
    put_u32_le(value + 16, status->overflow_dropped);
    put_u32_le(value + 20, status->transmitted);
    put_u32_le(value + 24, status->transport_discarded);
    put_u16_le(value + 28, status->queue_depth);
    put_u16_le(value + 30, status->queue_capacity);
}
