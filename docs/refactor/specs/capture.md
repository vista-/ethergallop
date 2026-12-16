# Passive Ethernet capture and BLE stream

S3 W5500 only. Capture is off at boot. Observe frames available to this interface, including [LLDP](lldp.md). No persistent capture, retransmission store or IP requirement. The secure [BLE session](ble.md) is the sink.

## Start, observe and stop

- Install RX and TX interception once after netif attach, before Ethernet starts. Observe RX before L2 TAP filtering. A frame consumed by the filter must never reach the stack again. Preserve lengths, metadata, buffer ownership and driver errors. Forward other frames exactly once.
- Timestamp TX before calling the original MAC transmit function. Record only success in the same still-active session. Leave the control-frame transmit path intact. Capture failure must not change forwarding or driver return values.
- `capture_start` requires initialization, a subscribed secure stream and positive ATT payload. Repeating start while active succeeds without reset. On a fresh start increment the 32-bit session number, skipping zero. Reset counters, FIFO and packet and batch sequences to zero. Do not autostart on subscribe. Command dispatch may succeed while the session is refused. Read status to confirm.
- For each eligible frame assign sequence before capacity check. Increment observed even if full. FIFO capacity is 32 records. Drop newest on overflow and count the gap. Copy up to 384 bytes without waiting for BLE. Increment queued only on admission.
- `capture_stop` is idempotent. Unsubscribe, link security loss, disconnect or transport unavailability also stop capture. Discard queued work and retain final counters until next start. A cable pull alone does not close BLE. Check connection generation, handle, session, subscription and security before each fragment. Late accounting for an old session must not affect a new one.

## Binary values

Use little-endian integers. Read 05 for 32-byte status.

| Offset | Type | Field |
| --- | --- | --- |
| 0, 1 | u8 each | Version 1, active (0/1) |
| 2 | u16 | Reserved zero |
| 4 | u32 | Session ID |
| 8, 12, 16 | u32 each | Observed, queued, queue drops |
| 20, 24 | u32 each | Records submitted, transport discards |
| 28, 30 | u16 each | Current queue depth, capacity |

Subscribe to 06. Each notification starts with 16 bytes. Offset 0 version 1 (u8), 1 flags (u8, bit 0 first and bit 1 last), 2 session ID (u32), 6 batch sequence (u32), 10 byte offset in batch (u16), 12 total batch bytes (u16), 14 reserved zero (u16). Payload is up to `min(MTU − 19, 498)` bytes. Group by session and batch. Require complete, in-range coverage before decoding.

A batch contains concatenated records. Each record has 18 fixed bytes plus captured bytes. Offset 0 packet sequence (u32), 4 microseconds since boot (u64), 12 original length (u16 saturated at 65535), 14 captured length (u16), 16 direction (u8, RX 0 or TX 1), 17 flags (u8, bit 0 truncated). Validate lengths before advancing.

Collect for up to 20 ms, targeting MTU minus 19 bytes capped at 1024 bytes. Always admit the first record even if it needs multiple fragments. Carry an overflowing record to the next batch. On temporary out-of-memory or try-again responses retry at 5 ms intervals, at most ten retries per fragment and subject to a one-second batch retry budget. Count records submitted only when every fragment was accepted by NimBLE. Otherwise charge the batch to transport discards. Notification submission does not prove delivery.

**Acceptance** — Test absent subscriber, repeated start, MTU 23 and 517, RX and TX ordering, failed TX, LLDP consumption, 384/385-byte frames, saturated queue, mid-batch stop, temporary pressure, handle reuse and immediate restart. Check status and decoded bytes. Confirm normal DHCP, LLDP and diagnostics still work under capture load. Use synthetic traffic for retained fixtures.

Evidence — `components/capture`, `main/board_eth_init_esp32s3_w5500.c` and the capture callbacks and stream task in `components/ble_gatt/{ble_gatt,capture_stream}.c`.
