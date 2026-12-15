#include <stdio.h>
#include "esp_console.h"
#include "esp_log.h"
#include "diag_cmd.h"
#include "diag_console.h"

static const char *TAG = "diag_console";

static int cmd_list(int argc, char **argv)
{
    diag_cmd_list();
    return 0;
}

static int cmd_run(int argc, char **argv)
{
    if (argc != 2) {
        printf("usage: run <name> -- try 'list' for available names\n");
        return 1;
    }
    if (diag_cmd_run(argv[1]) != ESP_OK) {
        printf("no such command: %s -- try 'list'\n", argv[1]);
        return 1;
    }
    return 0;
}

esp_err_t diag_console_start(void)
{
    esp_console_repl_t *repl = NULL;
    esp_console_repl_config_t repl_config = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    repl_config.prompt = "ethergallop>";

#if CONFIG_IDF_TARGET_ESP32S3
    esp_console_dev_usb_serial_jtag_config_t usb_config = ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_console_new_repl_usb_serial_jtag(&usb_config, &repl_config, &repl));
#else
    esp_console_dev_uart_config_t uart_config = ESP_CONSOLE_DEV_UART_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_console_new_repl_uart(&uart_config, &repl_config, &repl));
#endif

    const esp_console_cmd_t list_cmd = {
        .command = "list",
        .help = "List available on-demand diagnostics",
        .func = &cmd_list,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&list_cmd));

    const esp_console_cmd_t run_cmd = {
        .command = "run",
        .help = "Run an on-demand diagnostic: run <name>",
        .hint = "<name>",
        .func = &cmd_run,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&run_cmd));

    ESP_ERROR_CHECK(esp_console_start_repl(repl));
    ESP_LOGI(TAG, "Console ready -- try 'list' or 'run <name>'");
    return ESP_OK;
}
