# S3 firmware update, activation and rollback

Both S3 revisions use the [secured BLE service](ble.md) 07. Preserve the running application, partition table, identity and bonds. No P4 transport. Transfer a single ESP-IDF application image. The digest verifies integrity against the client's declaration. It does not authenticate a publisher. Board selection is client-supplied metadata.

## Flash layout and boot

Use 16 MiB flash, rollback enabled and `partitions_esp32s3.csv`. NVS at 0x9000 size 0x6000, OTA data at 0xf000 size 0x2000 and two 0x200000-byte apps at 0x20000 and 0x220000. A legacy single-app device needs separate serial migration. Never migrate via this protocol or erase NVS as a refactoring step.

Read running partition state at boot. When a running OTA slot has no metadata, complete normal startup, select that slot as boot partition and restart to establish a verified baseline. Other unexpected slot-state errors are fatal. For pending verification, [startup](boards.md) and successful BLE advertising share a 60000 ms budget from application entry. Mark valid and cancel rollback only after these checks. On checked failure request invalidation and rollback reboot. If rollback cannot execute, retain fatal error handling. No DHCP, peer connection or internet prerequisite.

## Transfer

All integers little-endian. Require encrypted, authenticated and bonded access, including reconnects. Control 08 uses acknowledged writes. Reject malformed lengths, unknown opcodes, mismatched board, invalid state and out-of-range sizes. Use the inactive update partition and require the running slot to be marked valid before starting.

| Opcode | Exact control bytes |
| --- | --- |
| 1 START | u8 opcode, u8 board (1 v0.67-YB, 2 dev-WS-S3-ETH), u32 raw size, 32 binary SHA-256 bytes over raw image. Total 38. |
| 5 START_COMPRESSED | Same with opcode 5 and appended u32 encoded size. Total 42. See [compression](compression.md). |
| 2 END | One byte. Verify once queued writes have drained. |
| 3 ACTIVATE | One byte. Only verified matching flash can become boot target. |
| 4 ABORT | One byte. Abandon pending update and release resources. |

Use 1–2097152 raw bytes fitting the available partition. A new start reserves a session before queueing work. Reject a second fresh start during starting, receiving, verification, verified or activating states. Control and data share an ordered eight-job queue. Queue rejection must restore reservations and accepted offsets. ATT success means enqueued. Flash operations belong to the worker.

For raw transfer write 09 with response. Prefix each 1–512 byte chunk (handler limit, additionally bounded by negotiated MTU and ATT value limits) with u32 absolute raw offset and fit ATT limits. Require current connection, matching mode, starting or receiving state, next accepted offset exactly and no overrun. Increase committed bytes only after successful flash write. On resource rejection retry from the unaccepted offset. Never infer flash completion from ATT success.

## Status and recovery

Read 0A for 43 bytes. Notify the subscribed secure peer with an 11-byte summary. Bytes 0 and 1 are u8 state and error. Offsets 2 and 6 are u32 committed raw bytes and u32 declared raw size. Read bytes 10–41 hold the verified readback hash or zeros. Byte 42 on read or byte 10 on notification indicates that the currently running image is valid. Notifications can be missed. Read status for authoritative progress.

| Value | State | Error with the same code |
| --- | --- | --- |
| 0 | Idle | None |
| 1 | Receiving | Format |
| 2 | Verifying | Board |
| 3 | Verified | Busy |
| 4 | Activating | Offset |
| 5 | Error | Size |
| 6 | Starting | Flash |
| 7 | — | Hash |
| 8 | — | Expired |

Disconnect while starting or receiving opens a 30 s RAM-only resume window. Already accepted work may commit. Reconnect securely, resubscribe and repeat START with identical board, sizes, mode and digest. Wait for receiving and read committed progress before continuing. Compressed resume uses its own checkpoint. On expiry abort the open writer and report expired. Power loss requires a new transfer. Verified state survives BLE disconnection in RAM.

The worker ignores END outside Receiving. During Receiving, END requires complete accepted and committed lengths and a complete encoded stream when applicable. Finalize using ESP-IDF image validation, then reread exactly the raw image size in 1024-byte blocks, compute SHA-256 and compare all 32 bytes. Only then publish Verified and the digest. No automatic activation. On ACTIVATE recheck state and digest, announce Activating, set boot partition, wait about 400 ms and reboot. On failure release decoder, abort any open OTA handle and report Error. A previously verified digest can remain readable if boot selection fails. Require Verified state before activation. Only the session connection can send END. With no owner, a secure connection may ABORT or activate a Verified image. ABORT clears counters, lengths, checkpoints, hash validity and resume state and returns to Idle.

**Acceptance** — Exercise both boards, swapped board, unconfirmed running slot, empty and oversized image, queue full, overlap, gap, duplicate start, disconnect with queued writes, expiry, partial END, bad image, read failure, hash mismatch and premature activation. With recoverable test hardware verify both slot directions, power interruption before activation, first serial boot, successful confirmation, forced startup failure and rollback with bonds intact.

Evidence — `components/ble_ota/ble_ota.c`, `main/app_main.c`, `partitions_esp32s3.csv` and `sdkconfig.defaults.esp32s3`.
