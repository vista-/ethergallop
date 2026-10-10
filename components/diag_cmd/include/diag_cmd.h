#pragma once
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DIAG_CMD_MAX_COMMANDS 8
#define DIAG_CMD_NAME_MAX     16

typedef void (*diag_cmd_fn_t)(void *ctx);

/**
 * Registers a named, on-demand diagnostic action. Each of this
 * project's diagnostic components (rfc2544, ptp_probe, netdiag)
 * calls this once from its own _start(), to expose a manual re-run
 * trigger on top of whichever auto-run-on-link/IP-event behavior it
 * already has -- see diag_cmd_run()'s doc comment below.
 *
 * Deliberately transport-agnostic: right now
 * components/diag_console wires this to a UART REPL ("run <name>");
 * a later BLE GATT write handler can call diag_cmd_run() directly
 * with no changes needed here.
 */
esp_err_t diag_cmd_register(const char *name, const char *description, diag_cmd_fn_t fn, void *ctx);

/** Removes a previously registered command; returns ESP_ERR_NOT_FOUND if absent. */
esp_err_t diag_cmd_unregister(const char *name);

/**
 * Runs the named command. What "running" means is entirely up to
 * the component that registered it -- for every diagnostic
 * component in this project today, it's "wake my already-running
 * task for one more pass", so this returns immediately; the actual
 * run happens asynchronously and reports through that component's
 * own logging/report struct, same as its automatic runs do.
 *
 * Calling this while a run is already in progress is safe (the
 * underlying trigger is a binary semaphore) but won't queue up a
 * second run -- it's a no-op until the current one finishes.
 *
 * Returns ESP_ERR_NOT_FOUND if no command with that name is registered.
 */
esp_err_t diag_cmd_run(const char *name);

/** Logs every registered command and its description. */
void diag_cmd_list(void);

#ifdef __cplusplus
}
#endif
