# BLE handover for the firmware and companion app refactors

**Decision from the owner** — Coordinate the S3 firmware and app cutover. Neither side needs to support the previous version. Ship one protocol per release. Keep a matched previous pair available for recovery.

**Recommendation** — Implement Report v3. Give each screen independently replaceable results, make test progress explicit and report whether Ethernet is enabled. Keep the existing command, capture and OTA formats. The proposed wire details below are for joint implementation and testing. They are absent from firmware at `b1d6014`. Agree on the shared fixtures and update the specs before implementation. The agreed wire contract then supersedes v2-only rules. [Report v2](specs/report.md) documents the baseline.

## Why a new version earns its cost

| Observed limitation | User impact | Decision |
| --- | --- | --- |
| `serialize_report` in `components/ble_gatt/ble_gatt.c` combines all sources under one revision. `send_report_chunk` rejects any superseded revision. | A PTP tick or MTR round can force a restart while the phone is fetching an unrelated gateway result. Large route histories and raw DHCP options travel with every refresh. | Replace the global report and per-chunk requests with independent section snapshots pushed over BLE. |
| `netdiag_report_t` has one whole-second start time for both families. Ping setup can yield `ran=true` with zero packets. TCP and STUN can return on DNS failure with `ran=false`. Portal `unknown` also represents the initial value. | The app cannot reliably tell a new run from an old one, waiting from skipped, or local failure from a completed measurement. | Give each family its own run identity and start time. Replace ambiguous progress flags in v3. |
| `connect_set_link` in `components/connect/connect.c` changes the driver state even without a carrier transition. The report only exposes `linkUp`. | After reconnect, a disabled port looks like an unplugged cable. | Report administrative and physical state separately, including changes while unplugged. This field alone would not justify a version bump. |

The primary speed gain to test is fewer bytes and fewer round trips before the **first useful result**. For example, an illustrative 4096-byte v2 snapshot needs 512 chunk requests at MTU 23 or 9 at MTU 517. A 240-byte v3 section needs 24 or 1 notifications respectively with the header below. These examples illustrate framing costs. Actual report sizes and delivery times still need measurement. Removing the fixed ping delay and letting IPv4 and IPv6 progress independently remain necessary [firmware work](plan.md).

## Proposed GATT changes

Use the [existing UUID prefix and security rules](specs/ble.md). Keep advertising service `01`. A characteristic UUID identifies a changed interface before the app attempts to parse its bytes. The leading byte identifies the payload version. Firmware Git tags are display values.

| Suffix | Cutover behavior |
| --- | --- |
| `02` Report and `04` chunk control | Retire both. Never send new frames on old UUIDs. |
| `0C` Report v3 | New notify-only characteristic under `01`. Sends the binary frames below. |
| `0D` Refresh v3 | New acknowledged write under `01`. Exactly two bytes, version `03` and section ID. ID zero requests all sections. |
| `03` Command | Keep existing UTF-8 commands. `get_identity` requests the identity section. ATT success still means accepted. |
| `05` and `06` | Keep [capture v1](specs/capture.md) status, framing, sequence and drop accounting. |
| `07` through `0B` | Keep [OTA](specs/ota.md) and [compressed OTA](specs/compression.md) unchanged, including confirmation, hash, resume and rollback. |

Discover on every connection and after Service Changed. Verify suffixes and properties before commands. Require the current encrypted, authenticated, bonded connection for refresh and every notification. Subscribe to `0C`, then write `03 00` once. The explicit refresh also works when subscription restoration precedes authentication. A successful refresh write queues a resend, including unchanged sections. An all-sections refresh must deliver all eight, including explicit clears, so the app can detect a missing section. Reject wrong size, version, unknown section, missing authorization or absent subscription. Reuse existing ATT error conventions. Do not retry malformed requests.

## Proposed Report v3 transport

One notification contains a 10-byte header followed by one or more bytes of a compact UTF-8 JSON section. Use unsigned little-endian integers. The header replaces the v2 JSON envelope and the descriptor. There is no separate per-fragment write.

| Offset | Width | Meaning |
| --- | --- | --- |
| 0 | 1 | Version 3 |
| 1 | 1 | Section ID, 1–8 |
| 2 | 4 | Section revision, nonzero, wraps from 0xffffffff to 1 |
| 6 | 2 | Byte offset in this section |
| 8 | 2 | Total section bytes including JSON syntax, excluding any terminator |

Limit the whole notification to `min(ATT_MTU − 3, 512)` bytes. Bound each JSON section to 1–24575 bytes, using the existing report storage ceiling. Never allocate that maximum for every section by default. An absent section is the four JSON bytes `null` and clears that section. For example, the complete LLDP withdrawal at revision 7 is `03 06 07 00 00 00 00 00 04 00 6e 75 6c 6c`. Refreshing only LLDP uses `03 06`.

### Section contents

Each section is a complete replacement for one part of the screen. Keep [existing field names, units and null rules](specs/report.md) except for the changes listed here. No JSON patches or global atomic snapshot are required.

| ID | Section | Payload |
| --- | --- | --- |
| 1 | Connection | Existing `connection` plus boolean `enabled` and numeric `linkId`. Move `ipv4.dhcp.rawOptions` into section 5. Add `addressId` to each family. |
| 2 | Identity | Object containing `deviceName`, `boardVersion` and `firmwareVersion`. |
| 3, 4 | IPv4, IPv6 diagnostics | Respective `netdiag` family object with the run and result changes below. |
| 5 | DHCP options | Object containing IPv4 `addressId` and `rawOptions` array, or null without a valid lease. An empty array is a valid observation. |
| 6 | LLDP | Existing neighbor object with `linkId`, or null. |
| 7 | Route | Existing `routeProbe` object with `linkId` and `runId`, or null. Keep hop ordering and MTR round semantics. |
| 8 | PTP | Existing `ptp` object with IPv4 `addressId`, or null. Keep `localPtpTimeNs` as a decimal string when valid and preserve all validity flags. |

Use unsigned 32-bit IDs local to a boot. Reserve zero for no active context. Advance `linkId` on each carrier acquisition. Advance a family's `addressId` on acquisition or replacement, including reacquisition of the same address after loss. Never reuse an ID on a different link before wrap. A failed driver operation leaves `enabled` unchanged. A successful `link_set` must publish changes even when `linkUp` stays false.

Send connection first and identity next on initial sync. Prioritize newly available measurements over bulk details and periodic refreshes. On a context change send connection before dependent results. Clear mismatched sections immediately on the phone and reject late results with obsolete IDs. Ignore a retained route from a previous link. A newly started route while offline can still report its own error with `linkId=0`. If a dependent update arrives without matching context, request connection and the affected section again. Never infer freshness from the host name or IP string alone.

### Diagnostic progress

- Keep family `state` values `pending`, `complete` and `notApplicable`. Each family carries `addressId`, `runId` and `startedMs` (integer milliseconds since boot, null before a run). Remove the shared `netdiag.uptimeS`. Increase `runId` for each actual family pass and each route job, including repeats on the same target. Coalesced triggers do not create phantom runs. Use zero before a run. A family with no usable address reports `notApplicable`, zero address and run IDs, null start time and no test objects. For a usable address awaiting its first pass, use `pending`, zero run ID, null start time and waiting tests.
- Replace each test's `ran` with `state`. Use `waiting` until started, `running` during the test, `done` for a completed observation, `failed` when no trustworthy measurement could be obtained and `skipped` for a test deliberately omitted. Include a stable `reason` for failed or skipped tests, otherwise null. Examples include `dns`, `setup`, `timeout`, `noGateway` and `captivePortal`. Preserve existing numeric error values where available. Treat unknown reasons generically.
- For `done` retain the v2 measurement fields including `ok` where present. Three sent pings and zero replies is a completed loss measurement. A refused TCP connection can be a completed negative result. DNS failure before opening a socket is a failed test. Omit unavailable measurements instead of fabricating zero values. Preserve `pmtud.error` on failure.
- Replace the bare `captivePortal` string with an object containing `state`, `reason` and `verdict`. Use null verdict while waiting or running. A completed classification can yield `unknown`. Keep `detected` and `notDetected` and the existing [early-exit rules](specs/portal.md).
- Replace the whole family atomically after validation. A new run clears just its own old measurements. Keep finished rows visible during the rest of the pass. A complete family has no waiting or running tests. Examples below show individual test objects, not standalone section payloads.

```json
[
  {"state":"running","reason":null},
  {"state":"done","reason":null,"ok":true,"port":80,"connectMs":12},
  {"state":"failed","reason":"dns"},
  {"state":"skipped","reason":"captivePortal"}
]
```

### Delivery and recovery

**Firmware** — Maintain independent revisions. Increase only the changed section's revision. Resending unchanged bytes keeps that revision. Finish a started section from immutable bytes. Allow an urgent section to interrupt a bulk transfer between frames, then resume at the next offset with the same revision. Coalesce ordinary changes to the latest pending value per section. Avoid starvation by giving other dirty sections turns between transfers. Preempt obsolete network data on invalidation. Do not hold up the first link or ping result behind a long background transfer. Use bounded buffers and retry on restored NimBLE capacity. Recheck connection generation and security before sending. Never block network callbacks on BLE.

**Companion** — Assemble by connection, section and revision. Validate header, nonempty payload, total, bounds and consistent metadata before copying. Ignore identical duplicate ranges. Reject conflicting overlaps. Decode only after complete coverage. Keep the latest valid data visible during replacement unless its context expired. Within a connection use unsigned modular revision ordering with a half-range comparison. Drop old fragments. Never merge across reconnects.

**Recovery** — Track the expected sections after each refresh. On missing sections or inconsistent fragments, request just the affected sections again. On a stalled pass or missing terminal update, refresh even if no incomplete fragment was seen. Request all on foreground return, reconnect or uncertain context. Bound retries and show stale or unavailable state if recovery fails. Clear partial buffers and pending requests on disconnect, security loss or MTU renegotiation. Re-establish the subscription and refresh before displaying live data. A refresh never reruns a test.

## Changes that can stay local

- **Command outcomes** — `diag_cmd_run` currently reports dispatch even if `capture_start_session` refuses. Consider a separate tested fix to propagate the operation error through the dispatcher and ATT mapping. This changes acceptance behavior and needs a separate owner decision. Confirm via capture status. Defer a new request-ID and command-result protocol unless the app needs exact correlation across multiple simultaneous commands. A run ID alone does not acknowledge a particular write.
- **Capture** — The existing status and stream already carry versions and session IDs. At MTU 23 the 32-byte status needs a long read. Verify the app obtains a coherent session and retries inconsistent reads. No packet format change is needed for report scheduling.
- **OTA** — Preserve the deployed upgrade route. The existing status read distinguishes verified bytes and boot confirmation. Compressed progress already separates consumed and committed offsets. Measure BLE contention before considering changes to transfer pacing. No new service, opcode or flash layout is justified by report latency.

## Coordinated delivery and acceptance

1. Record the [v2 phone baseline](specs/companion.md) with the old pair before replacing either endpoint. The owner's approximately 4 s IPv4 and 8 s IPv6 share one uptime origin. Compare first rendered measurement, final result, bytes transferred, failed transfers and memory use on both S3 profiles.
2. Before coding, freeze shared examples for discovery, refresh, fragmentation, every section, each test state and reason, invalidation and recovery. Update the [BLE](specs/ble.md) and [report](specs/report.md) specs in the same change. Firmware encodes and the companion decodes the same fixture bytes. Test MTUs 23 and 517, UTF-8 splits, corruption, wrap, duplicate frames, missing final notifications and stale connections.
3. Exercise delayed DHCP, slow portal, independent family completion, repeated runs, same-address reacquisition, unplug during transfer and administrative off/on without a cable. Verify PTP and MTR updates never restart an unrelated download. Repeat with capture pressure. Verify first measurements render earlier on matched slow fixtures and final results remain correct.
4. Release the matched pair together. Where upgrading over BLE, use the existing app to transfer and activate the new firmware before switching apps. After reboot, use the matched new app to rediscover, verify identity and boot confirmation and check retained bonds. Keep a serial recovery path. On a mismatched pair show an incompatibility message where the app can detect it and prevent operational writes. Do not implement fallback parsing or dual publication.
5. Exercise automatic rollback to old firmware, then restore the matched old app. Confirm recovery without erasing NVS. A new app discovering old firmware after rollback must stay in the incompatible state. Verify P4 console and wired diagnostics are unaffected.
