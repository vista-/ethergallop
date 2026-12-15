#include "ble_ota.h"

#include <string.h>
#include <stdlib.h>
#include "board_profile.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "host/ble_gap.h"
#include "host/ble_hs.h"
#include "host/ble_uuid.h"
#include "psa/crypto.h"
#include "os/os_mbuf.h"
#include "miniz.h"

#define OTA_QUEUE_DEPTH 8
#define OTA_CHUNK_MAX 512
#define OTA_IMAGE_MAX (2U * 1024U * 1024U)
#define OTA_RESUME_MS 30000
#define OTA_RAW_BLOCK 16384U
#define OTA_COMPRESSED_BLOCK_MAX 16402U
#define OTA_COMPRESSED_DATA_MAX 508U
#define OTA_COMPRESSED_WINDOW 6U

enum { OP_START = 1, OP_END = 2, OP_ACTIVATE = 3, OP_ABORT = 4, OP_START_COMPRESSED = 5 };
enum { ST_IDLE, ST_RECEIVING, ST_VERIFYING, ST_VERIFIED, ST_ACTIVATING, ST_ERROR,
       ST_STARTING };
enum { ERR_NONE, ERR_FORMAT, ERR_BOARD, ERR_BUSY, ERR_OFFSET, ERR_SIZE,
       ERR_FLASH, ERR_HASH, ERR_EXPIRED };

typedef enum { JOB_START, JOB_DATA, JOB_END, JOB_ABORT, JOB_ACTIVATE } job_type_t;
typedef struct {
    job_type_t type;
    uint32_t offset;
    uint32_t size;
    uint8_t board_id;
    uint16_t len;
    bool resume;
    bool compressed;
    uint8_t digest[32];
    uint8_t data[OTA_CHUNK_MAX];
} ota_job_t;

static const char *TAG = "ble_ota";
static const ble_uuid128_t service_uuid = BLE_UUID128_INIT(
    0x07,0x00,0x00,0x48,0x47,0x45,0x6d,0x9a,0x81,0x4e,0x6b,0x1a,0x4e,0x4d,0x9e,0x7b);
static const ble_uuid128_t control_uuid = BLE_UUID128_INIT(
    0x08,0x00,0x00,0x48,0x47,0x45,0x6d,0x9a,0x81,0x4e,0x6b,0x1a,0x4e,0x4d,0x9e,0x7b);
static const ble_uuid128_t data_uuid = BLE_UUID128_INIT(
    0x09,0x00,0x00,0x48,0x47,0x45,0x6d,0x9a,0x81,0x4e,0x6b,0x1a,0x4e,0x4d,0x9e,0x7b);
static const ble_uuid128_t status_uuid = BLE_UUID128_INIT(
    0x0a,0x00,0x00,0x48,0x47,0x45,0x6d,0x9a,0x81,0x4e,0x6b,0x1a,0x4e,0x4d,0x9e,0x7b);
static const ble_uuid128_t compressed_data_uuid = BLE_UUID128_INIT(
    0x0b,0x00,0x00,0x48,0x47,0x45,0x6d,0x9a,0x81,0x4e,0x6b,0x1a,0x4e,0x4d,0x9e,0x7b);
static uint16_t status_handle;
static uint16_t subscribed_conn = BLE_HS_CONN_HANDLE_NONE;
static QueueHandle_t jobs;
static TaskHandle_t worker;
static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
static uint8_t state, error_code;
static uint32_t committed, expected, image_size;
static uint32_t encoded_total, encoded_expected, encoded_consumed, encoded_committed;
static bool compressed_mode;
static bool resume_barrier;
static uint8_t declared_hash[32], flashed_hash[32];
static bool flashed_hash_valid;
static TickType_t resume_deadline;
static uint16_t session_conn = BLE_HS_CONN_HANDLE_NONE;
static bool start_pending;
static const esp_partition_t *target_partition;
static esp_ota_handle_t ota_handle;
static bool ota_open;
static uint8_t *compressed_output;
static tinfl_decompressor *decompressor;
static uint8_t block_header_bytes;
static uint16_t block_input_remaining;
static size_t block_output_len;

#if defined(CONFIG_ETHERGALLOP_S3_BOARD_V067_YB)
#define THIS_BOARD_ID 1
#elif defined(CONFIG_ETHERGALLOP_S3_BOARD_DEV_WS_S3_ETH)
#define THIS_BOARD_ID 2
#else
#error "BLE OTA supports only the ESP32-S3 EtherGallop board profiles"
#endif

static void set_state(uint8_t st, uint8_t err)
{
    portENTER_CRITICAL(&mux);
    state = st; error_code = err;
    portEXIT_CRITICAL(&mux);
}

static int secure_connection(uint16_t conn)
{
    struct ble_gap_conn_desc desc;
    return ble_gap_conn_find(conn, &desc) == 0 && desc.sec_state.encrypted &&
           desc.sec_state.authenticated && desc.sec_state.bonded;
}

static bool running_image_confirmed(void)
{
    esp_ota_img_states_t running_state;
    return esp_ota_get_state_partition(esp_ota_get_running_partition(), &running_state) == ESP_OK &&
           running_state == ESP_OTA_IMG_VALID;
}

static uint32_t get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24;
}

static int control_access(uint16_t conn, uint16_t attr,
                          struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)attr; (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return BLE_ATT_ERR_UNLIKELY;
    if (!secure_connection(conn)) return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
    uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
    uint8_t b[42];
    if (len < 1 || len > sizeof(b) || os_mbuf_copydata(ctxt->om, 0, len, b))
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    ota_job_t job = {0};
    uint8_t prior_state = ST_IDLE;
    uint8_t prior_error = ERR_NONE;
    uint16_t prior_session_conn = BLE_HS_CONN_HANDLE_NONE;
    TickType_t prior_resume_deadline = 0;
    uint32_t prior_image_size = 0, prior_expected = 0, prior_committed = 0;
    uint32_t prior_encoded_total = 0, prior_encoded_expected = 0, prior_encoded_consumed = 0, prior_encoded_committed = 0;
    bool prior_compressed = false;
    bool prior_resume_barrier = false;
    uint8_t prior_hash[sizeof(declared_hash)];
    bool prior_flashed_hash_valid = false;
    switch (b[0]) {
    case OP_START:
    case OP_START_COMPRESSED: {
        job.compressed = b[0] == OP_START_COMPRESSED;
        if (len != (job.compressed ? 42 : 38)) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        job.type = JOB_START; job.board_id = b[1]; job.size = get_u32(&b[2]);
        memcpy(job.digest, &b[6], 32);
        job.offset = job.compressed ? get_u32(&b[38]) : job.size;
        if (job.board_id != THIS_BOARD_ID || !job.size || job.size > OTA_IMAGE_MAX ||
            !running_image_confirmed()) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
        if (job.compressed && (!job.offset || job.offset > ((job.size + OTA_RAW_BLOCK - 1) / OTA_RAW_BLOCK) * (OTA_COMPRESSED_BLOCK_MAX + 2U)))
            return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
        const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
        if (!next || job.size > next->size) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
        portENTER_CRITICAL(&mux);
        prior_state = state; prior_error = error_code; prior_resume_barrier = resume_barrier;
        prior_session_conn = session_conn;
        prior_resume_deadline = resume_deadline;
        if (state == ST_RECEIVING || (state == ST_STARTING && resume_barrier)) {
            if (job.board_id != THIS_BOARD_ID || job.size != image_size ||
                memcmp(job.digest, declared_hash, sizeof(declared_hash)) != 0 ||
                job.compressed != compressed_mode ||
                (job.compressed && job.offset != encoded_total) || !resume_deadline ||
                (int32_t)(xTaskGetTickCount() - resume_deadline) >= 0) {
                portEXIT_CRITICAL(&mux);
                return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
            }
            job.resume = true;
            state = ST_STARTING;
            resume_barrier = true;
            session_conn = conn;
            resume_deadline = 0;
        } else if (state == ST_IDLE || state == ST_ERROR) {
            prior_state = state;
            prior_error = error_code;
            prior_image_size = image_size;
            prior_expected = expected;
            prior_committed = committed;
            prior_encoded_total = encoded_total; prior_encoded_expected = encoded_expected;
            prior_encoded_consumed = encoded_consumed; prior_encoded_committed = encoded_committed;
            prior_compressed = compressed_mode;
            prior_flashed_hash_valid = flashed_hash_valid;
            memcpy(prior_hash, declared_hash, sizeof(prior_hash));
            if (start_pending) {
                portEXIT_CRITICAL(&mux);
                return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
            }
            state = ST_STARTING;
            error_code = ERR_NONE;
            image_size = job.size;
            expected = committed = 0;
            compressed_mode = job.compressed;
            resume_barrier = false;
            encoded_total = job.compressed ? job.offset : job.size;
            encoded_expected = encoded_consumed = encoded_committed = 0;
            memcpy(declared_hash, job.digest, sizeof(declared_hash));
            flashed_hash_valid = false;
            start_pending = true;
            resume_deadline = 0;
            session_conn = conn;
        } else {
            portEXIT_CRITICAL(&mux);
            return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
        }
        portEXIT_CRITICAL(&mux);
        break;
    }
    case OP_END: if (len != 1) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN; job.type = JOB_END; break;
    case OP_ACTIVATE: if (len != 1) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN; job.type = JOB_ACTIVATE; break;
    case OP_ABORT: if (len != 1) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN; job.type = JOB_ABORT; break;
    default: return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
    if (job.type != JOB_START) {
        portENTER_CRITICAL(&mux);
        bool active = session_conn == conn ||
                      (job.type == JOB_ABORT && session_conn == BLE_HS_CONN_HANDLE_NONE) ||
                      (job.type == JOB_ACTIVATE && state == ST_VERIFIED &&
                       session_conn == BLE_HS_CONN_HANDLE_NONE);
        portEXIT_CRITICAL(&mux);
        if (!active) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
    if (xQueueSend(jobs, &job, 0) != pdTRUE) {
        if (job.type == JOB_START && !job.resume) {
            portENTER_CRITICAL(&mux);
            state = prior_state; error_code = prior_error;
            image_size = prior_image_size; expected = prior_expected; committed = prior_committed;
            encoded_total = prior_encoded_total; encoded_expected = prior_encoded_expected;
            encoded_consumed = prior_encoded_consumed; encoded_committed = prior_encoded_committed;
            compressed_mode = prior_compressed;
            memcpy(declared_hash, prior_hash, sizeof(declared_hash));
            flashed_hash_valid = prior_flashed_hash_valid;
            start_pending = false;
            resume_barrier = false;
            session_conn = prior_session_conn;
            resume_deadline = prior_resume_deadline;
            portEXIT_CRITICAL(&mux);
        } else if (job.type == JOB_START && job.resume) {
            portENTER_CRITICAL(&mux);
            state = prior_state;
            resume_barrier = prior_resume_barrier;
            session_conn = prior_session_conn;
            resume_deadline = prior_resume_deadline;
            portEXIT_CRITICAL(&mux);
        }
        return BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    return 0;
}

static int data_access(uint16_t conn, uint16_t attr,
                       struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)attr; (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return BLE_ATT_ERR_UNLIKELY;
    if (!secure_connection(conn)) return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
    uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
    if (len < 5 || len > OTA_CHUNK_MAX + 4) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    ota_job_t job = {0};
    job.type = JOB_DATA;
    uint8_t prefix[4];
    if (os_mbuf_copydata(ctxt->om, 0, sizeof(prefix), prefix)) return BLE_ATT_ERR_UNLIKELY;
    job.offset = get_u32(prefix);
    job.len = (uint16_t)(len - 4);
    if (os_mbuf_copydata(ctxt->om, 4, job.len, job.data)) return BLE_ATT_ERR_UNLIKELY;
    portENTER_CRITICAL(&mux);
    bool acceptable = !compressed_mode && session_conn == conn &&
                      (state == ST_RECEIVING || state == ST_STARTING) && job.offset == expected &&
                      job.len <= image_size - expected;
    if (acceptable) expected += job.len;
    portEXIT_CRITICAL(&mux);
    if (!acceptable) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    if (xQueueSend(jobs, &job, 0) != pdTRUE) {
        portENTER_CRITICAL(&mux); expected -= job.len; portEXIT_CRITICAL(&mux);
        return BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    return 0;
}

static int compressed_data_access(uint16_t conn, uint16_t attr,
                                  struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)attr; (void)arg;
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        if (!secure_connection(conn)) return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
        uint8_t b[8];
        portENTER_CRITICAL(&mux);
        if (session_conn != conn) { portEXIT_CRITICAL(&mux); return BLE_ATT_ERR_VALUE_NOT_ALLOWED; }
        put_u32(b, encoded_consumed); put_u32(b + 4, encoded_committed);
        portEXIT_CRITICAL(&mux);
        return os_mbuf_append(ctxt->om, b, sizeof(b)) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return BLE_ATT_ERR_UNLIKELY;
    if (!secure_connection(conn)) return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
    uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
    if (len < 5 || len > OTA_CHUNK_MAX) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    ota_job_t job = {0};
    job.type = JOB_DATA; job.compressed = true;
    uint8_t prefix[4];
    if (os_mbuf_copydata(ctxt->om, 0, sizeof(prefix), prefix)) return BLE_ATT_ERR_UNLIKELY;
    job.offset = get_u32(prefix); job.len = (uint16_t)(len - 4);
    if (os_mbuf_copydata(ctxt->om, 4, job.len, job.data)) return BLE_ATT_ERR_UNLIKELY;
    UBaseType_t queue_spaces = uxQueueSpacesAvailable(jobs);
    portENTER_CRITICAL(&mux);
    uint32_t outstanding = encoded_expected - encoded_consumed;
    bool acceptable = compressed_mode && !resume_barrier && session_conn == conn &&
        (state == ST_RECEIVING || state == ST_STARTING) && job.offset == encoded_expected &&
        job.len <= encoded_total - encoded_expected &&
        outstanding + job.len <= OTA_COMPRESSED_WINDOW * OTA_COMPRESSED_DATA_MAX &&
        queue_spaces > 2;
    if (acceptable) encoded_expected += job.len;
    portEXIT_CRITICAL(&mux);
    if (!acceptable) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    if (xQueueSend(jobs, &job, 0) != pdTRUE) {
        portENTER_CRITICAL(&mux); encoded_expected -= job.len; portEXIT_CRITICAL(&mux);
        return BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    return 0;
}

static int status_access(uint16_t conn, uint16_t attr,
                         struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)attr; (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) return BLE_ATT_ERR_UNLIKELY;
    if (!secure_connection(conn)) return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
    uint8_t b[43];
    portENTER_CRITICAL(&mux);
    b[0] = state; b[1] = error_code; put_u32(&b[2], committed); put_u32(&b[6], image_size);
    if (flashed_hash_valid) memcpy(&b[10], flashed_hash, 32);
    else memset(&b[10], 0, 32);
    portEXIT_CRITICAL(&mux);
    esp_ota_img_states_t running_state;
    b[42] = esp_ota_get_state_partition(esp_ota_get_running_partition(), &running_state) == ESP_OK &&
            running_state == ESP_OTA_IMG_VALID;
    return os_mbuf_append(ctxt->om, b, sizeof(b)) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static const struct ble_gatt_chr_def chars[] = {
    {.uuid=&control_uuid.u,.access_cb=control_access,.flags=BLE_GATT_CHR_F_WRITE|BLE_GATT_CHR_F_WRITE_ENC|BLE_GATT_CHR_F_WRITE_AUTHEN},
    {.uuid=&data_uuid.u,.access_cb=data_access,.flags=BLE_GATT_CHR_F_WRITE|BLE_GATT_CHR_F_WRITE_ENC|BLE_GATT_CHR_F_WRITE_AUTHEN},
    {.uuid=&compressed_data_uuid.u,.access_cb=compressed_data_access,.flags=BLE_GATT_CHR_F_READ|BLE_GATT_CHR_F_READ_ENC|BLE_GATT_CHR_F_READ_AUTHEN|BLE_GATT_CHR_F_WRITE_NO_RSP|BLE_GATT_CHR_F_WRITE_ENC|BLE_GATT_CHR_F_WRITE_AUTHEN},
    {.uuid=&status_uuid.u,.access_cb=status_access,.flags=BLE_GATT_CHR_F_READ|BLE_GATT_CHR_F_READ_ENC|BLE_GATT_CHR_F_READ_AUTHEN|BLE_GATT_CHR_F_NOTIFY,.val_handle=&status_handle},
    {0}
};
static const struct ble_gatt_svc_def services[] = {
    {.type=BLE_GATT_SVC_TYPE_PRIMARY,.uuid=&service_uuid.u,.characteristics=chars}, {0}
};

const struct ble_gatt_svc_def *ble_ota_gatt_service(void) { return services; }

static void notify_status(void)
{
    uint16_t conn;
    portENTER_CRITICAL(&mux); conn = subscribed_conn; portEXIT_CRITICAL(&mux);
    if (conn == BLE_HS_CONN_HANDLE_NONE || !status_handle || !secure_connection(conn)) return;
    uint8_t b[11];
    portENTER_CRITICAL(&mux);
    b[0]=state; b[1]=error_code; put_u32(&b[2], committed); put_u32(&b[6], image_size);
    portEXIT_CRITICAL(&mux);
    esp_ota_img_states_t running_state;
    b[10] = esp_ota_get_state_partition(esp_ota_get_running_partition(), &running_state) == ESP_OK &&
            running_state == ESP_OTA_IMG_VALID;
    struct os_mbuf *om = ble_hs_mbuf_from_flat(b, sizeof(b));
    if (om) (void)ble_gatts_notify_custom(conn, status_handle, om);
}

void ble_ota_on_subscribe(uint16_t conn, uint16_t attr, bool enabled)
{
    if (attr != status_handle) return;
    portENTER_CRITICAL(&mux); subscribed_conn = enabled ? conn : BLE_HS_CONN_HANDLE_NONE; portEXIT_CRITICAL(&mux);
    if (enabled) notify_status();
}

void ble_ota_on_disconnect(uint16_t conn)
{
    portENTER_CRITICAL(&mux);
    if (subscribed_conn == conn) subscribed_conn = BLE_HS_CONN_HANDLE_NONE;
    if (session_conn == conn && (state == ST_RECEIVING || state == ST_STARTING || start_pending))
        resume_deadline = xTaskGetTickCount() + pdMS_TO_TICKS(OTA_RESUME_MS);
    if (session_conn == conn) session_conn = BLE_HS_CONN_HANDLE_NONE;
    portEXIT_CRITICAL(&mux);
}

static void reset_compressed_block(void)
{
    block_header_bytes = 0;
    block_input_remaining = 0;
    block_output_len = 0;
}

static void free_compressed_buffers(void)
{
    free(compressed_output); compressed_output = NULL;
    free(decompressor); decompressor = NULL;
    reset_compressed_block();
}

static void fail(uint8_t err)
{
    portENTER_CRITICAL(&mux);
    state = ST_ERROR; error_code = err; start_pending = false; resume_barrier = false;
    portEXIT_CRITICAL(&mux);
    if (ota_open) { esp_ota_abort(ota_handle); ota_open = false; }
    free_compressed_buffers();
    notify_status();
}

static uint8_t consume_compressed(const uint8_t *data, size_t len)
{
    uint32_t cursor = encoded_consumed;
    while (len) {
        if (committed >= image_size) return ERR_FORMAT;
        if (block_header_bytes < 2) {
            block_input_remaining |= (uint16_t)*data++ << (8 * block_header_bytes);
            ++block_header_bytes;
            ++cursor;
            --len;
            if (block_header_bytes == 2) {
                if (!block_input_remaining || block_input_remaining > OTA_COMPRESSED_BLOCK_MAX)
                    return ERR_FORMAT;
                tinfl_init(decompressor);
            }
            continue;
        }

        size_t in_len = len < block_input_remaining ? len : block_input_remaining;
        size_t offered = in_len;
        size_t wanted = image_size - committed < OTA_RAW_BLOCK ? image_size - committed : OTA_RAW_BLOCK;
        size_t out_len = wanted - block_output_len;
        uint32_t flags = TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF;
        if (offered < block_input_remaining) flags |= TINFL_FLAG_HAS_MORE_INPUT;
        tinfl_status rc = tinfl_decompress(decompressor, data, &in_len, compressed_output,
            compressed_output + block_output_len, &out_len, flags);
        if (in_len != offered) return ERR_FORMAT;
        block_input_remaining -= in_len;
        block_output_len += out_len;
        data += in_len;
        len -= in_len;
        cursor += in_len;
        if (rc == TINFL_STATUS_NEEDS_MORE_INPUT && block_input_remaining) continue;
        if (rc != TINFL_STATUS_DONE || block_input_remaining || block_output_len != wanted)
            return ERR_FORMAT;
        if (esp_ota_write(ota_handle, compressed_output, wanted) != ESP_OK) return ERR_FLASH;
        portENTER_CRITICAL(&mux);
        committed += wanted;
        encoded_consumed = encoded_committed = cursor;
        portEXIT_CRITICAL(&mux);
        reset_compressed_block();
        notify_status();
    }
    portENTER_CRITICAL(&mux); encoded_consumed = cursor; portEXIT_CRITICAL(&mux);
    return ERR_NONE;
}

static void worker_task(void *arg)
{
    (void)arg;
    ota_job_t job;
    for (;;) {
        if (xQueueReceive(jobs, &job, pdMS_TO_TICKS(250)) != pdTRUE) {
            if (state == ST_RECEIVING && resume_deadline &&
                (int32_t)(xTaskGetTickCount() - resume_deadline) >= 0) fail(ERR_EXPIRED);
            continue;
        }
        if (job.type == JOB_START) {
            if (job.resume) {
                if (state == ST_STARTING && job.board_id == THIS_BOARD_ID && job.size == image_size &&
                    job.compressed == compressed_mode && (!job.compressed || job.offset == encoded_total) &&
                    memcmp(job.digest, declared_hash, 32) == 0) {
                    reset_compressed_block();
                    portENTER_CRITICAL(&mux);
                    encoded_expected = encoded_consumed = encoded_committed;
                    state = ST_RECEIVING;
                    resume_barrier = false;
                    portEXIT_CRITICAL(&mux);
                    notify_status(); continue;
                }
                continue;
            }
            /* A second START must never damage an in-flight or verified image. */
            if (state == ST_RECEIVING || (state == ST_STARTING && !start_pending) ||
                state == ST_VERIFYING || state == ST_VERIFIED ||
                state == ST_ACTIVATING) {
                ESP_LOGW(TAG, "Ignoring START while OTA state=%u", state);
                continue;
            }
            if (job.board_id != THIS_BOARD_ID) { fail(ERR_BOARD); continue; }
            if (!running_image_confirmed()) {
                ESP_LOGW(TAG, "OTA START blocked: running image is unconfirmed");
                fail(ERR_BUSY); continue;
            }
            if (!job.size || job.size > OTA_IMAGE_MAX) { fail(ERR_SIZE); continue; }
            target_partition = esp_ota_get_next_update_partition(NULL);
            if (!target_partition || job.size > target_partition->size) { fail(ERR_SIZE); continue; }
            if (job.compressed) {
                compressed_output = malloc(OTA_RAW_BLOCK);
                decompressor = malloc(sizeof(*decompressor));
                if (!compressed_output || !decompressor) {
                    ESP_LOGW(TAG, "Compressed OTA allocation failed: output=%u decoder=%u free=%u largest=%u",
                             OTA_RAW_BLOCK, (unsigned)sizeof(*decompressor),
                             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
                    fail(ERR_BUSY); continue;
                }
                reset_compressed_block();
            }
            if (esp_ota_begin(target_partition, job.size, &ota_handle) != ESP_OK) { fail(ERR_FLASH); continue; }
            ota_open = true;
            portENTER_CRITICAL(&mux); start_pending = false; portEXIT_CRITICAL(&mux);
            set_state(ST_RECEIVING, ERR_NONE); notify_status();
        } else if (job.type == JOB_DATA) {
            if (state != ST_RECEIVING && !(state == ST_STARTING && resume_barrier)) continue;
            if (job.compressed) {
                uint8_t err = compressed_mode ? consume_compressed(job.data, job.len) : ERR_FORMAT;
                if (err != ERR_NONE) { fail(err); continue; }
            } else {
                if (compressed_mode || esp_ota_write(ota_handle, job.data, job.len) != ESP_OK) { fail(ERR_FLASH); continue; }
                portENTER_CRITICAL(&mux); committed += job.len; portEXIT_CRITICAL(&mux);
            }
            notify_status();
        } else if (job.type == JOB_END) {
            if (state != ST_RECEIVING) continue;
            if ((!compressed_mode && (expected != image_size || committed != image_size)) ||
                (compressed_mode && (encoded_expected != encoded_total || encoded_consumed != encoded_total ||
                 encoded_committed != encoded_total || block_header_bytes || committed != image_size))) {
                fail(ERR_SIZE); continue;
            }
            set_state(ST_VERIFYING, ERR_NONE); notify_status();
            free_compressed_buffers();
            esp_err_t e = esp_ota_end(ota_handle); ota_open = false;
            if (e != ESP_OK) { fail(ERR_FLASH); continue; }
            psa_hash_operation_t sha = PSA_HASH_OPERATION_INIT;
            uint8_t buf[1024]; uint32_t off=0;
            psa_status_t hash_rc = psa_hash_setup(&sha, PSA_ALG_SHA_256);
            if (hash_rc != PSA_SUCCESS) { psa_hash_abort(&sha); fail(ERR_HASH); continue; }
            while (off < image_size) {
                size_t n = image_size - off < sizeof(buf) ? image_size - off : sizeof(buf);
                if (esp_partition_read(target_partition, off, buf, n) != ESP_OK ||
                    psa_hash_update(&sha, buf, n) != PSA_SUCCESS) { off = UINT32_MAX; break; }
                off += n;
            }
            size_t hash_len = 0;
            if (off != UINT32_MAX)
                hash_rc = psa_hash_finish(&sha, flashed_hash, sizeof(flashed_hash), &hash_len);
            psa_hash_abort(&sha);
            if (off == UINT32_MAX || hash_rc != PSA_SUCCESS || hash_len != sizeof(flashed_hash) ||
                memcmp(flashed_hash, declared_hash, sizeof(flashed_hash)) != 0) {
                fail(ERR_HASH); continue;
            }
            portENTER_CRITICAL(&mux);
            flashed_hash_valid = true;
            state = ST_VERIFIED;
            error_code = ERR_NONE;
            portEXIT_CRITICAL(&mux);
            notify_status();
        } else if (job.type == JOB_ABORT) {
            portENTER_CRITICAL(&mux); state = ST_STARTING; error_code = ERR_NONE;
            session_conn = BLE_HS_CONN_HANDLE_NONE; portEXIT_CRITICAL(&mux);
            if (ota_open) { esp_ota_abort(ota_handle); ota_open = false; }
            free_compressed_buffers();
            portENTER_CRITICAL(&mux);
            expected = committed = image_size = 0; resume_deadline = 0; flashed_hash_valid=false;
            encoded_total = encoded_expected = encoded_consumed = encoded_committed = 0;
            compressed_mode = false;
            resume_barrier = false;
            start_pending = false; session_conn = BLE_HS_CONN_HANDLE_NONE;
            portEXIT_CRITICAL(&mux);
            set_state(ST_IDLE, ERR_NONE); notify_status();
        } else if (job.type == JOB_ACTIVATE) {
            if (state != ST_VERIFIED || !flashed_hash_valid ||
                memcmp(flashed_hash, declared_hash, 32) != 0) { fail(ERR_HASH); continue; }
            set_state(ST_ACTIVATING, ERR_NONE); notify_status();
            if (esp_ota_set_boot_partition(target_partition) != ESP_OK) { fail(ERR_FLASH); continue; }
            vTaskDelay(pdMS_TO_TICKS(400));
            esp_restart();
        }
    }
}

esp_err_t ble_ota_init(void)
{
    if (jobs) return ESP_ERR_INVALID_STATE;
    jobs = xQueueCreate(OTA_QUEUE_DEPTH, sizeof(ota_job_t));
    if (!jobs) return ESP_ERR_NO_MEM;
    if (xTaskCreate(worker_task, "ble_ota", 6144, NULL, 5, &worker) != pdPASS) {
        vQueueDelete(jobs); jobs = NULL; return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
