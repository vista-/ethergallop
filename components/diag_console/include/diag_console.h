#pragma once
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Starts a console REPL (USB Serial/JTAG on S3, UART on P4) with `list` (show
 * registered on-demand diagnostics, via diag_cmd_list()) and
 * `run <name>` (trigger one, via diag_cmd_run()).
 *
 * This is today's transport for diag_cmd -- a stand-in for the BLE
 * service planned later. A future BLE write handler calls
 * diag_cmd_run() directly from its own characteristic write
 * callback; nothing in diag_cmd or the diagnostic components
 * themselves needs to change when that's added, only a new
 * component alongside this one.
 */
esp_err_t diag_console_start(void);

#ifdef __cplusplus
}
#endif
