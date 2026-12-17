# BLE handover for the firmware and companion app refactors

**Decision from the owner** — Coordinate the S3 firmware and app cutover. Neither side needs to support the previous version. Ship one protocol per release. Keep a matched previous pair available for recovery.

**Agreed contract** — Report v3 uses [Protocol Buffers](../../protocol/report.proto) and is the only report protocol for the coordinated release. Give each screen independently replaceable results, make test progress explicit and report whether Ethernet is enabled. Keep the existing command, capture and OTA formats. Use these [shared bytes and examples](fixtures/report-v3.json) for firmware and app tests. The eight sections in the initial sync are ordered by ID in the fixture. The app must also accept interleaving. This contract supersedes v2-only rules. [Report v2](../specs/report.md) documents the baseline.

## Limitations at b1d6014 and migration decisions

| Observed limitation | User impact | Decision |
| --- | --- | --- |
| `serialize_report` in `components/ble_gatt/ble_gatt.c` combines all sources under one revision. `send_report_chunk` rejects any superseded revision. | A PTP tick or MTR round can force a restart while the phone is fetching an unrelated gateway result. Large route histories and raw DHCP options travel with every refresh. | Replace the global report and per-chunk requests with independent section snapshots pushed over BLE. |
| `netdiag_report_t` has one whole-second start time for both families. Ping setup can yield `ran=true` with zero packets. TCP and STUN can return on DNS failure with `ran=false`. Portal `unknown` also represents the initial value. | The app cannot reliably tell a new run from an old one, waiting from skipped, or local failure from a completed measurement. | Give each family its own run identity and start time. Replace ambiguous progress flags in v3. |
| `connect_set_link` in `components/connect/connect.c` changes the driver state even without a carrier transition. The report only exposes `linkUp`. | After reconnect, a disabled port looks like an unplugged cable. | Report administrative and physical state separately, including changes while unplugged. This field alone would not justify a version bump. |

The primary speed gain to test is fewer bytes and fewer round trips before the **first useful result**. For example, an illustrative 4096-byte v2 snapshot needs 512 chunk requests at MTU 23 or 9 at MTU 517. A 240-byte v3 section needs 24 or 1 notifications respectively with the header below. These examples illustrate framing costs. See the [measured fixture sizes](verification.md). Measure actual phone delivery times on both S3 profiles. Check the [independent diagnostic workers](../specs/diagnostics.md) separately from transfer costs.

## GATT changes

Use the [existing UUID prefix and security rules](../specs/ble.md). Keep advertising service `01`. A characteristic UUID identifies a changed interface before the app attempts to parse its bytes. The leading byte identifies the payload version. Firmware Git tags are display values.

| Suffix | Cutover behavior |
| --- | --- |
| `02` Report and `04` chunk control | Retire both. Never send new frames on old UUIDs. |
| `0C` Report v3 | New notify-only characteristic under `01`. Sends the binary frames below. |
| `0D` Refresh v3 | New acknowledged write under `01`. Exactly two bytes, version `03` and section ID. ID zero requests all sections. |
| `03` Command | Keep existing UTF-8 commands. `get_identity` requests the identity section. ATT success still means accepted. |
| `05` and `06` | Keep [capture v1](../specs/capture.md) status, framing, sequence and drop accounting. |
| `07` through `0B` | Keep [OTA](../specs/ota.md) and [compressed OTA](../specs/compression.md) unchanged, including confirmation, hash, resume and rollback. |

Discover on every connection and after Service Changed. Verify suffixes and properties before commands. Require the current encrypted, authenticated, bonded connection for refresh and every notification. Subscribe to `0C`, then write `03 00` once. The explicit refresh also works when subscription restoration precedes authentication. A successful refresh write queues a resend, including unchanged sections. An all-sections refresh must deliver all eight, including explicit clears, so the app can detect a missing section. Reject wrong size, version, unknown section, missing authorization or absent subscription. Reuse existing ATT error conventions. Do not retry malformed requests.

## Report v3 transport

One notification contains a 10-byte header followed by one or more bytes of a serialized `eg.Section`. Use unsigned little-endian integers for the header. The payload follows standard proto3 binary encoding. Do not prefix it with a length or append a terminator. There is no separate per-fragment write.

| Offset | Width | Meaning |
| --- | --- | --- |
| 0 | 1 | Version 3 |
| 1 | 1 | Section ID, 1–8 |
| 2 | 4 | Section revision, nonzero, wraps from 0xffffffff to 1 |
| 6 | 2 | Byte offset in this section |
| 8 | 2 | Total serialized Section bytes excluding the BLE header |

Limit the whole notification to `min(ATT_MTU − 3, 512)` bytes. Accept section lengths 1–8192. Treat payloads as binary throughout. Each fragment may split a varint, submessage or string. Reject a missing payload choice or a choice that disagrees with the section ID. The only exception is `clear = true` (bytes `48 01`) for sections 5–8. An LLDP withdrawal at revision 7 is `03 06 07 00 00 00 00 00 02 00 48 01`. Refresh just LLDP with `03 06`.

### Companion integration

Generate from the repository root with `protoc -I protocol --dart_out=<existing-output-directory> protocol/report.proto` and the Dart protoc plugin. The app needs the Dart protobuf runtime. Keep nanopb options on the firmware side. Reassemble a complete section before calling `Section.fromBuffer`. Use the generated oneof discriminator, presence checks and enum values. Reject invalid required context before updating a screen. Ignore unknown additive fields. No JSON fallback.

The [fixture file](fixtures/report-v3.json) is a test container. Each entry under `initial`, `dualStack`, `linkLoss` or the standalone `lldpWithdrawal` includes the MTU, section ID, revision, ordered hex notifications and expected ProtoJSON. Bytes in expected results use base64 and 64-bit integers use decimal strings. Expect implicit defaults to be omitted. Test `initial` first, then the changed sections under `dualStack` and `linkLoss`. Use `lldpWithdrawal` as a separate case after `initial`. Decode its hex frames into bytes before feeding the client. Compare decoded values and field presence. Protobuf permits different field orderings. Never compare a reserialized phone message with the original to decide if it is valid.

### Section contents

Each section is a complete replacement. The number in the header matches the field number in the `Section.payload` oneof. Read snake_case schema names as lowerCamelCase in Dart.

| ID | Choice | Interpretation |
| --- | --- | --- |
| 1 | connection | Enabled, carrier, link ID and per-family address IDs. Absent DHCP means no usable lease. Prefix lengths have presence. |
| 2 | identity | Device name, board and firmware versions, [Ethernet MAC](../specs/report.md#ethernet-mac) and diagnostic targets. No PIN. |
| 3, 4 | ipv4, ipv6 | One family pass per section. Only IPv4 includes portal and STUN. |
| 5 | options | Address ID and ordered, repeatable DHCP options. Present with zero entries is distinct from clear. Render bytes as hex if needed. Truncation means original length exceeds byte count. |
| 6 | lldp | Link ID, neighbor TTL, observed text bytes including [VLAN name](../specs/report.md#lldp-vlan-name) (empty if absent) and optional PVID. Decode untrusted text with replacement for malformed UTF-8. |
| 7 | route | Link ID, run ID and current route including all completed hops. Preserve order and MTR round. |
| 8 | ptp | [Link ID for L2 or IPv4 address ID for UDP](../specs/report.md#ptp-observation-context), states, master data, counters and timing estimates. Render clock IDs as 16 hex digits. Keep 64-bit nanoseconds exact, including above 2^53. Optional timing values, master, GM and announce presence replace separate validity flags. Profile is default for transportSpecific zero and unsupported otherwise. |

Use unsigned 32-bit IDs local to a boot. Reserve zero for no active context. Advance `linkId` on each carrier acquisition. Advance a family's `addressId` on acquisition or replacement, including reacquisition of the same address after loss. Never reuse an ID on a different link before wrap. A failed driver operation leaves `enabled` unchanged. A successful `link_set` must publish changes even when `linkUp` stays false.

Send connection first and identity next on initial sync. Prioritize newly available measurements over bulk details and periodic refreshes. On a context change send connection before dependent results. Clear mismatched sections immediately on the phone and reject late results with obsolete IDs. Ignore a retained route from a previous link. A newly started route while offline can still report its own error with `linkId=0`. If a dependent update arrives without matching context, request connection and the affected section again. Never infer freshness from the host name or IP string alone.

### Diagnostic progress

- Keep family `state` values `pending`, `complete` and `notApplicable`. Each family carries `addressId`, `runId` and `startedMs` (integer milliseconds since boot, absent before a run). Remove the shared `netdiag.uptimeS`. Increase `runId` for each actual family pass and each route job, including repeats on the same target. Coalesced triggers do not create phantom runs. Use zero before a run. A family with no usable address reports `notApplicable`, zero address and run IDs, absent start time and no test objects. For a usable address awaiting its first pass, use `pending`, zero run ID, absent start time and waiting tests.
- Replace each test's `ran` with `state`. Use `waiting` until started, `running` during the test, `done` for a completed observation, `failed` when no trustworthy measurement could be obtained and `skipped` for a test deliberately omitted. Include a stable `reason` for failed or skipped tests, otherwise unspecified. Failure reasons are `dns`, `setup`, `timeout` or `io`. Skip reasons are `noGateway` or `captivePortal`. Preserve existing numeric error values where available. Treat unknown reasons generically.
- For `done` use the measured fields in the schema. TCP retains `ok`. Successful external IP and PMTU measurements use `done` and failures use `failed`. Decode external IP and route target bytes as observed text. Derive family configuration from a nonzero address ID. Three sent pings and zero replies is a completed loss measurement. A refused TCP connection can be a completed negative result. DNS failure before opening a socket is a failed test. Omit unavailable measurements instead of fabricating zero values. Preserve `pmtud.error` on failure.
- Replace the bare `captivePortal` string with an object containing `state`, `reason` and `verdict`. Omit the verdict while waiting or running. A completed classification can yield `unknown`. Keep `detected` and `notDetected` and the existing [early-exit rules](../specs/portal.md).
- Replace the whole family atomically after validation. A new run clears just its own old measurements. Keep finished rows visible during the rest of the pass. A complete family has no waiting or running tests.

### Delivery and recovery

**Firmware** — Maintain independent revisions. Increase only the changed section's revision. Resending unchanged bytes keeps that revision. Finish a started section from immutable bytes. Allow an urgent section to interrupt a bulk transfer between frames, then resume at the next offset with the same revision. Coalesce ordinary changes to the latest pending value per section. Avoid starvation by giving other dirty sections turns between transfers. Preempt obsolete network data on invalidation. Do not hold up the first link or ping result behind a long background transfer. Use bounded buffers and retry on restored NimBLE capacity. Recheck connection generation and security before sending. Never block network callbacks on BLE.

**Companion** — Assemble by connection, section and revision. Validate header, nonempty payload, total, bounds and consistent metadata before copying. Ignore identical duplicate ranges. Reject conflicting overlaps. Decode only after complete coverage. Keep the latest valid data visible during replacement unless its context expired. Within a connection use unsigned modular revision ordering with a half-range comparison. Drop old fragments. Never merge across reconnects.

**Recovery** — Track the expected sections after each refresh. On missing sections or inconsistent fragments, request just the affected sections again. On a stalled pass or missing terminal update, refresh even if no incomplete fragment was seen. Request all on foreground return, reconnect or uncertain context. Bound retries and show stale or unavailable state if recovery fails. Clear partial buffers and pending requests on disconnect, security loss or MTU renegotiation. Re-establish the subscription and refresh before displaying live data. A refresh never reruns a test.

## Changes that can stay local

- **Command outcomes** — `diag_cmd_run` currently reports dispatch even if `capture_start_session` refuses. Consider a separate tested fix to propagate the operation error through the dispatcher and ATT mapping. This changes acceptance behavior and needs a separate owner decision. Confirm via capture status. Defer a new request-ID and command-result protocol unless the app needs exact correlation across multiple simultaneous commands. A run ID alone does not acknowledge a particular write.
- **Capture** — The existing status and stream already carry versions and session IDs. At MTU 23 the 32-byte status needs a long read. Verify the app obtains a coherent session and retries inconsistent reads. No packet format change is needed for report scheduling.
- **OTA** — Preserve the deployed upgrade route. The existing status read distinguishes verified bytes and boot confirmation. Compressed progress already separates consumed and committed offsets. Measure BLE contention before considering changes to transfer pacing. No new service, opcode or flash layout is justified by report latency.

## Coordinated delivery and acceptance

1. Record the [v2 phone baseline](../specs/companion.md) with the old pair before replacing either endpoint. The owner's approximately 4 s IPv4 and 8 s IPv6 share one uptime origin. Compare first rendered measurement, final result, bytes transferred, failed transfers and memory use on both S3 profiles.
2. Maintain shared examples for discovery, refresh, fragmentation, every section, each test state and reason, invalidation and recovery. Update the [BLE](../specs/ble.md) and [report](../specs/report.md) specs in the same change. Firmware encodes and the companion decodes the same fixture bytes. Test MTUs 23 and 517, split varints and UTF-8, corruption, wrap, duplicate frames, missing final notifications and stale connections.
3. Exercise delayed DHCP, slow portal, independent family completion, repeated runs, same-address reacquisition, unplug during transfer and administrative off/on without a cable. Verify PTP and MTR updates never restart an unrelated download. Repeat with capture pressure. Verify first measurements render earlier on matched slow fixtures and final results remain correct.
4. Release the matched pair together. Where upgrading over BLE, use the existing app to transfer and activate the new firmware before switching apps. After reboot, use the matched new app to rediscover, verify identity and boot confirmation and check retained bonds. Keep a serial recovery path. On a mismatched pair show an incompatibility message where the app can detect it and prevent operational writes. Do not implement fallback parsing or dual publication.
5. Exercise automatic rollback to old firmware, then restore the matched old app. Confirm recovery without erasing NVS. A new app discovering old firmware after rollback must stay in the incompatible state. Verify P4 console and wired diagnostics are unaffected.
