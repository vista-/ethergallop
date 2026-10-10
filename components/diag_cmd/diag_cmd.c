#include <string.h>
#include "esp_log.h"
#include "diag_cmd.h"

static const char *TAG = "diag_cmd";

typedef struct {
    char name[DIAG_CMD_NAME_MAX];
    const char *description;
    diag_cmd_fn_t fn;
    void *ctx;
    bool used;
} cmd_slot_t;

static cmd_slot_t s_cmds[DIAG_CMD_MAX_COMMANDS];

esp_err_t diag_cmd_register(const char *name, const char *description, diag_cmd_fn_t fn, void *ctx)
{
    for (int i = 0; i < DIAG_CMD_MAX_COMMANDS; i++) {
        if (!s_cmds[i].used) {
            strlcpy(s_cmds[i].name, name, sizeof(s_cmds[i].name));
            s_cmds[i].description = description;
            s_cmds[i].fn = fn;
            s_cmds[i].ctx = ctx;
            s_cmds[i].used = true;
            return ESP_OK;
        }
    }
    ESP_LOGE(TAG, "diag_cmd_register: registry full (max %d)", DIAG_CMD_MAX_COMMANDS);
    return ESP_ERR_NO_MEM;
}

esp_err_t diag_cmd_unregister(const char *name)
{
    for (int i = 0; i < DIAG_CMD_MAX_COMMANDS; i++) {
        if (s_cmds[i].used && strcmp(s_cmds[i].name, name) == 0) {
            memset(&s_cmds[i], 0, sizeof(s_cmds[i]));
            return ESP_OK;
        }
    }
    return ESP_ERR_NOT_FOUND;
}

esp_err_t diag_cmd_run(const char *name)
{
    for (int i = 0; i < DIAG_CMD_MAX_COMMANDS; i++) {
        if (s_cmds[i].used && strcmp(s_cmds[i].name, name) == 0) {
            s_cmds[i].fn(s_cmds[i].ctx);
            return ESP_OK;
        }
    }
    return ESP_ERR_NOT_FOUND;
}

void diag_cmd_list(void)
{
    ESP_LOGI(TAG, "Available on-demand commands:");
    for (int i = 0; i < DIAG_CMD_MAX_COMMANDS; i++) {
        if (s_cmds[i].used) {
            ESP_LOGI(TAG, "  %-12s %s", s_cmds[i].name, s_cmds[i].description);
        }
    }
}
