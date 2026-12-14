#include "ble_ota.h"

#include <string.h>
#include "board_profile.h"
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

#define OTA_QUEUE_DEPTH 8
#define OTA_CHUNK_MAX 512
#define OTA_IMAGE_MAX (2U * 1024U * 1024U)
#define OTA_RESUME_MS 30000

enum { OP_START = 1, OP_END = 2, OP_ACTIVATE = 3, OP_ABORT = 4 };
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
static uint16_t status_handle;
static uint16_t subscribed_conn = BLE_HS_CONN_HANDLE_NONE;
static QueueHandle_t jobs;
static TaskHandle_t worker;
static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
static uint8_t state, error_code;
static uint32_t committed, expected, image_size;
static uint8_t declared_hash[32], flashed_hash[32];
static bool flashed_hash_valid;
static TickType_t resume_deadline;
static uint16_t session_conn = BLE_HS_CONN_HANDLE_NONE;
static bool start_pending;
static const esp_partition_t *target_partition;
static esp_ota_handle_t ota_handle;
static bool ota_open;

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
    uint8_t b[38];
    if (len < 1 || len > sizeof(b) || os_mbuf_copydata(ctxt->om, 0, len, b))
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    ota_job_t job = {0};
    uint8_t prior_state = ST_IDLE;
    uint8_t prior_error = ERR_NONE;
    uint16_t prior_session_conn = BLE_HS_CONN_HANDLE_NONE;
    TickType_t prior_resume_deadline = 0;
    uint32_t prior_image_size = 0, prior_expected = 0, prior_committed = 0;
    uint8_t prior_hash[sizeof(declared_hash)];
    bool prior_flashed_hash_valid = false;
    switch (b[0]) {
    case OP_START:
        if (len != 38) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        job.type = JOB_START; job.board_id = b[1]; job.size = get_u32(&b[2]);
        memcpy(job.digest, &b[6], 32);
        if (job.board_id != THIS_BOARD_ID || !job.size || job.size > OTA_IMAGE_MAX ||
            !running_image_confirmed()) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
        const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
        if (!next || job.size > next->size) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
        portENTER_CRITICAL(&mux);
        prior_session_conn = session_conn;
        prior_resume_deadline = resume_deadline;
        if (state == ST_RECEIVING) {
            if (job.board_id != THIS_BOARD_ID || job.size != image_size ||
                memcmp(job.digest, declared_hash, sizeof(declared_hash)) != 0 || !resume_deadline ||
                (int32_t)(xTaskGetTickCount() - resume_deadline) >= 0) {
                portEXIT_CRITICAL(&mux);
                return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
            }
            job.resume = true;
            session_conn = conn;
            resume_deadline = 0;
        } else if (state == ST_IDLE || state == ST_ERROR) {
            prior_state = state;
            prior_error = error_code;
            prior_image_size = image_size;
            prior_expected = expected;
            prior_committed = committed;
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
    case OP_END: if (len != 1) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN; job.type = JOB_END; break;
    case OP_ACTIVATE: if (len != 1) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN; job.type = JOB_ACTIVATE; break;
    case OP_ABORT: if (len != 1) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN; job.type = JOB_ABORT; break;
    default: return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
    if (xQueueSend(jobs, &job, 0) != pdTRUE) {
        if (job.type == JOB_START && !job.resume) {
            portENTER_CRITICAL(&mux);
            state = prior_state; error_code = prior_error;
            image_size = prior_image_size; expected = prior_expected; committed = prior_committed;
            memcpy(declared_hash, prior_hash, sizeof(declared_hash));
            flashed_hash_valid = prior_flashed_hash_valid;
            start_pending = false;
            session_conn = prior_session_conn;
            resume_deadline = prior_resume_deadline;
            portEXIT_CRITICAL(&mux);
        } else if (job.type == JOB_START && job.resume) {
            portENTER_CRITICAL(&mux);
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
    bool acceptable = (state == ST_RECEIVING || state == ST_STARTING) && job.offset == expected &&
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

static void fail(uint8_t err)
{
    if (ota_open) { esp_ota_abort(ota_handle); ota_open = false; }
    portENTER_CRITICAL(&mux); start_pending = false; portEXIT_CRITICAL(&mux);
    set_state(ST_ERROR, err); notify_status();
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
                if (state == ST_RECEIVING && job.board_id == THIS_BOARD_ID &&
                    job.size == image_size && memcmp(job.digest, declared_hash, 32) == 0) {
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
            if (!running_image_confirmed()) { fail(ERR_BUSY); continue; }
            if (!job.size || job.size > OTA_IMAGE_MAX) { fail(ERR_SIZE); continue; }
            target_partition = esp_ota_get_next_update_partition(NULL);
            if (!target_partition || job.size > target_partition->size) { fail(ERR_SIZE); continue; }
            if (esp_ota_begin(target_partition, job.size, &ota_handle) != ESP_OK) { fail(ERR_FLASH); continue; }
            ota_open = true;
            portENTER_CRITICAL(&mux); start_pending = false; portEXIT_CRITICAL(&mux);
            set_state(ST_RECEIVING, ERR_NONE); notify_status();
        } else if (job.type == JOB_DATA) {
            if (state != ST_RECEIVING) continue;
            if (esp_ota_write(ota_handle, job.data, job.len) != ESP_OK) { fail(ERR_FLASH); continue; }
            portENTER_CRITICAL(&mux);
            committed += job.len;
            portEXIT_CRITICAL(&mux);
            notify_status();
        } else if (job.type == JOB_END) {
            if (state != ST_RECEIVING) continue;
            if (expected != image_size || committed != image_size) { fail(ERR_SIZE); continue; }
            set_state(ST_VERIFYING, ERR_NONE); notify_status();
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
            if (ota_open) { esp_ota_abort(ota_handle); ota_open = false; }
            portENTER_CRITICAL(&mux);
            expected = committed = image_size = 0; resume_deadline = 0; flashed_hash_valid=false;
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
