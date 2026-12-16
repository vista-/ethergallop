#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define DEVICE_NAME_MAX 31
#define BLE_SHARED_PASSKEY 123456

esp_err_t load_identity(char name[DEVICE_NAME_MAX + 1], uint32_t *passkey);
bool valid_device_name(const char *name, size_t len);
size_t advertised_name_length(const char *name);
int update_identity(char *command, size_t command_len, char *current_name, uint32_t *passkey,
                    SemaphoreHandle_t mutex);
