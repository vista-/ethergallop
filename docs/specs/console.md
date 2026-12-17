# Local command console

Use the [board console](boards.md) and ESP-IDF REPL prompt `ethergallop>`. The console works without BLE or an IP address. `list` logs registered names and descriptions in slot order. `run <name>` compares case-sensitive names and invokes the matching handler. Return 0 for dispatch, even if the operation later fails. Long diagnostics run outside the REPL.

| Name | Availability | Effect |
| --- | --- | --- |
| `capture_start` | S3 | Request [capture](capture.md) under existing stream prerequisites |
| `capture_stop` | S3 | Stop capture |
| `ptp` | Both | Trigger the [board-specific PTP action](ptp.md) |
| `netdiag` | Both | Queue [both diagnostic families](diagnostics.md) |

This table gives normal registration order. Route requests, link controls, device settings and firmware update have no equivalent `run` entry. Wrong argument count returns 1 and prints `usage: run <name> -- try 'list' for available names`. Unknown names return 1 and print `no such command: <name> -- try 'list'`.

The registry currently has eight slots and 16-byte name storage including terminator. Register during startup. The first matching slot wins. Full registration returns `ESP_ERR_NO_MEM`. Failed multi-step setup must undo partial registration before freeing handler state. BLE shares dispatch for selected commands, without granting arbitrary console access.

**Acceptance** — On both consoles check list, missing/extra arguments, case mismatch and a valid request while disconnected. Confirm prompt stays usable during a pass. On S3 check capture with and without a ready BLE stream. Exercise registration rollback and full registry before modifying it.

Evidence — `components/diag_console`, `components/diag_cmd` and `diag_cmd_register` call sites.
