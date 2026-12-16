#include "identity.h"
#include <stdio.h>
#include <string.h>
#include "esp_mac.h"
#include "nvs.h"
#include "esp_log.h"
#include "host/ble_hs.h"
#include "host/ble_store.h"
#include "services/gap/ble_svc_gap.h"
#include "lldp.h"

static const char *TAG = "ble_identity";

esp_err_t load_identity(char name[DEVICE_NAME_MAX + 1], uint32_t *passkey)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("ble_identity", NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    size_t len = DEVICE_NAME_MAX + 1;
    err = nvs_get_str(nvs, "name", name, &len);
    if (err == ESP_ERR_NVS_NOT_FOUND || err == ESP_ERR_NVS_INVALID_LENGTH ||
        (err == ESP_OK && !valid_device_name(name, strlen(name)))) {
        uint8_t mac[6];
        err = esp_read_mac(mac, ESP_MAC_ETH);
        if (err == ESP_OK) {
            snprintf(name, DEVICE_NAME_MAX + 1, "EtherGallop-%02x%02x%02x", mac[3], mac[4], mac[5]);
            err = nvs_set_str(nvs, "name", name);
        }
    }
    if (err == ESP_OK) {
        uint32_t pin = BLE_SHARED_PASSKEY;
        esp_err_t pin_err = nvs_get_u32(nvs, "pin", &pin);
        if (pin_err != ESP_OK && pin_err != ESP_ERR_NVS_NOT_FOUND)
            err = pin_err;
        else if (pin <= 999999)
            *passkey = pin;
        else
            err = ESP_ERR_INVALID_STATE;
    }
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    return err;
}

bool valid_device_name(const char *name, size_t len)
{
    if (!len || len > DEVICE_NAME_MAX) return false;
    for (size_t i = 0; i < len;) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x20 || c == 0x7f) return false;
        size_t n = c < 0x80 ? 1
                            : (c >= 0xc2 && c <= 0xdf   ? 2
                               : c >= 0xe0 && c <= 0xef ? 3
                               : c >= 0xf0 && c <= 0xf4 ? 4
                                                        : 0);
        if (!n || i + n > len) return false;
        for (size_t j = 1; j < n; ++j)
            if (((unsigned char)name[i + j] & 0xc0) != 0x80) return false;
        if (n == 2 && c == 0xc2 && (unsigned char)name[i + 1] <= 0x9f) return false;
        if (n == 3 && c == 0xe0 && (unsigned char)name[i + 1] < 0xa0) return false;
        if (n == 3 && c == 0xed && (unsigned char)name[i + 1] >= 0xa0) return false;
        if (n == 4 && c == 0xf0 && (unsigned char)name[i + 1] < 0x90) return false;
        if (n == 4 && c == 0xf4 && (unsigned char)name[i + 1] >= 0x90) return false;
        i += n;
    }
    return true;
}

size_t advertised_name_length(const char *name)
{
    size_t len = strlen(name);
    if (len <= 29) return len;
    len = 29;
    while (len && ((unsigned char)name[len] & 0xc0) == 0x80)
        --len;
    return len;
}

int update_identity(char *command, size_t command_len, char *current_name, uint32_t *passkey,
                    SemaphoreHandle_t mutex)
{
    if (strncmp(command, "set_name ", 9) == 0) {
        const char *name = command + 9;
        size_t len = command_len - 9;
        if (!valid_device_name(name, len)) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
        char replacement[DEVICE_NAME_MAX + 1] = {0};
        memcpy(replacement, name, len);
        char old_name[DEVICE_NAME_MAX + 1];
        memcpy(old_name, current_name, sizeof(old_name));
        if (ble_svc_gap_device_name_set(replacement) != 0) return BLE_ATT_ERR_UNLIKELY;
        nvs_handle_t nvs;
        esp_err_t err = nvs_open("ble_identity", NVS_READWRITE, &nvs);
        if (err == ESP_OK) {
            err = nvs_set_str(nvs, "name", replacement);
            if (err == ESP_OK) err = nvs_commit(nvs);
            nvs_close(nvs);
        }
        if (err != ESP_OK) {
            ble_svc_gap_device_name_set(old_name);
            return BLE_ATT_ERR_UNLIKELY;
        }
        xSemaphoreTake(mutex, portMAX_DELAY);
        memcpy(current_name, replacement, DEVICE_NAME_MAX + 1);
        xSemaphoreGive(mutex);
        lldp_set_system_name(replacement);
        return 0;
    }
    if (strncmp(command, "set_pin ", 8) == 0) {
        if (command_len != 14) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
        uint32_t pin = 0;
        for (size_t i = 8; i < 14; ++i) {
            if (command[i] < '0' || command[i] > '9') return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
            pin = pin * 10 + (uint32_t)(command[i] - '0');
        }
        uint32_t old_pin = (*passkey);
        nvs_handle_t nvs;
        esp_err_t err = nvs_open("ble_identity", NVS_READWRITE, &nvs);
        if (err == ESP_OK) {
            err = nvs_set_u32(nvs, "pin", pin);
            if (err == ESP_OK) err = nvs_commit(nvs);
            nvs_close(nvs);
        }
        if (err != ESP_OK) return BLE_ATT_ERR_UNLIKELY;
        int clear_rc = ble_store_clear();
        if (clear_rc != 0) {
            if (nvs_open("ble_identity", NVS_READWRITE, &nvs) == ESP_OK) {
                nvs_set_u32(nvs, "pin", old_pin);
                nvs_commit(nvs);
                nvs_close(nvs);
            }
            return BLE_ATT_ERR_UNLIKELY;
        }
        (*passkey) = pin;
        return 0;
    }
    if (strncmp(command, "set_name_pin ", 13) == 0) {
        const char *name = command + 13;
        const char *separator = NULL;
        for (const char *p = name; p < command + command_len; ++p) {
            if (*p == ' ') separator = p;
        }
        if (!separator || (size_t)(command + command_len - separator) != 7)
            return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
        size_t name_len = (size_t)(separator - name);
        if (!valid_device_name(name, name_len)) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
        uint32_t pin = 0;
        for (size_t i = 1; i <= 6; ++i) {
            char digit = separator[i];
            if (digit < '0' || digit > '9') return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
            pin = pin * 10 + (uint32_t)(digit - '0');
        }

        char replacement[DEVICE_NAME_MAX + 1] = {0};
        memcpy(replacement, name, name_len);
        char old_name[DEVICE_NAME_MAX + 1];
        memcpy(old_name, current_name, sizeof(old_name));
        uint32_t old_pin = (*passkey);
        nvs_handle_t nvs;
        esp_err_t err = nvs_open("ble_identity", NVS_READWRITE, &nvs);
        if (err == ESP_OK) {
            err = nvs_set_str(nvs, "name", replacement);
            if (err == ESP_OK) err = nvs_set_u32(nvs, "pin", pin);
            if (err == ESP_OK) err = nvs_commit(nvs);
            nvs_close(nvs);
        }
        if (err != ESP_OK) {
            if (nvs_open("ble_identity", NVS_READWRITE, &nvs) == ESP_OK) {
                esp_err_t rollback = nvs_set_str(nvs, "name", old_name);
                if (rollback == ESP_OK) rollback = nvs_set_u32(nvs, "pin", old_pin);
                if (rollback == ESP_OK) rollback = nvs_commit(nvs);
                nvs_close(nvs);
                if (rollback != ESP_OK) ESP_LOGE(TAG, "Could not roll back combined identity NVS update");
            }
            return BLE_ATT_ERR_UNLIKELY;
        }

        int gap_rc = ble_svc_gap_device_name_set(replacement);
        int bond_rc = gap_rc == 0 ? ble_store_clear() : -1;
        if (gap_rc != 0 || bond_rc != 0) {
            esp_err_t rollback = nvs_open("ble_identity", NVS_READWRITE, &nvs);
            if (rollback == ESP_OK) {
                rollback = nvs_set_str(nvs, "name", old_name);
                if (rollback == ESP_OK) rollback = nvs_set_u32(nvs, "pin", old_pin);
                if (rollback == ESP_OK) rollback = nvs_commit(nvs);
                nvs_close(nvs);
            }
            int restore_rc = ble_svc_gap_device_name_set(old_name);
            if (rollback != ESP_OK || restore_rc != 0) {
                ESP_LOGE(TAG, "Could not fully roll back combined identity update");
            }
            return BLE_ATT_ERR_UNLIKELY;
        }
        xSemaphoreTake(mutex, portMAX_DELAY);
        memcpy(current_name, replacement, DEVICE_NAME_MAX + 1);
        (*passkey) = pin;
        xSemaphoreGive(mutex);
        lldp_set_system_name(replacement);
        return 0;
    }

    return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
}
