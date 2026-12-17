# EtherGallop firmware refactor plan

This is a handoff for separate, reviewable agent tasks. Baseline is Git `b1d6014`, including the three supported board profiles. The inventory below is based on source inspection. No hardware results are implied. Use [the implementation checks](verification.md) to distinguish host and build results from outstanding release checks.

**BLE and companion-app responsiveness are release criteria.** On S3, people should see the connection and each useful measurement while slower tests continue. The owner observes IPv4 reports around 4 s and IPv6 around 8 s from the start of tester uptime. Measure both from the same origin. Use the [companion UX spec](../specs/companion.md) for before-and-after comparisons and acceptance. Use matched measurements to judge improvement.

## Contract and scope

The specs distinguish the behavior to keep from the required improvements. They stand alone so an implementer can work without copying the firmware. Evidence paths give reviewers a way to resolve discrepancies. Treat handovers outside this directory as context. Some are local drafts absent from Git. If a spec and a real client or device disagree, reproduce the difference and ask the owner before changing observable behavior.

The owner confirmed there are no external consumers of the C APIs. Remove proven-unused exports after checking callbacks, build variants, weak hooks and registration by name. BLE clients, console users, physical boards and installed devices remain compatibility boundaries. The approved changes are the two isolated corrections in tasks 1 and 2 and progressive report delivery in task 2A. Establish new passing baselines for those cases. Preserve security, final measurement semantics and P4 operation.

**BLE cutover** — The owner chose a coordinated firmware and companion release without cross-version support. Use the [BLE handover](handover.md) to review the approved Report v3 changes in task 2A. The [proto3 schema](../../protocol/report.proto) defines v3. Generate both endpoints from it. Keep firmware-specific bounds in the adjacent options file. Keep v2 for baseline comparison only. Preserve all wire formats outside that agreement. Other behavior changes need separate decisions, including the capture command error propagation suggested in the handover.

| Feature and acceptance cases | Current implementation | Tasks |
| --- | --- | --- |
| [Companion UX and timing](../specs/companion.md) | S3 report producers, BLE transport and external phone app | 0, 2A, 5, 7, 8, 10 |
| [Boards, build and startup](../specs/boards.md) | `main`, `board_profile`, root CMake and defaults | 0, 3, 10 |
| [Console and registry](../specs/console.md) | `diag_cmd`, `diag_console` | 3, 10 |
| [Carrier, DHCP, IPv6 and link controls](../specs/connectivity.md) | `connect` | 1, 2A, 4 |
| [Automatic diagnostics, ping, TCP and external IP](../specs/diagnostics.md) | `netdiag` | 2, 2A, 5 |
| [Portal detection](../specs/portal.md) | `connect` and `netdiag/captive_portal.c` | 1, 2A, 5 |
| [STUN measurements](../specs/stun.md) | `netdiag/stun.c` | 5 |
| [Path MTU](../specs/pmtud.md) | `netdiag/pmtud.c` | 5 |
| [Interactive route probes](../specs/routes.md) | `netdiag/route_probe.c` | 2A, 5, 7 |
| [LLDP](../specs/lldp.md) | `lldp` and `net_headers` | 6 |
| [PTP](../specs/ptp.md) | `ptp_probe` | 6 |
| [BLE, identity and commands](../specs/ble.md) | `ble_gatt` | 2A, 7 |
| [Baseline Report v2 and progressive delivery](../specs/report.md) | `ble_gatt` | 2A, 7 |
| [Packet capture](../specs/capture.md) | `capture` and `ble_gatt` | 8 |
| [Firmware update and rollback](../specs/ota.md) | `ble_ota` and `main` | 9 |
| [Compressed update](../specs/compression.md) | `ble_ota` | 9 |

## Working agreement for each agent

1. Take one numbered task or one named subtask. Read its linked specs, `git status --short` and current source. Trace callers, initialization, callbacks, Kconfig, component manifests, CMake and cleanup paths. Check the baseline at your starting commit. Protect unrelated edits and generated local configuration.
2. Write or reuse the smallest test covering the boundary before moving it. Use existing code unchanged for characterization where possible. If it is inseparable, record a black-box result, extract mechanically in a separate buildable change and run the same inputs again. Do not mix a move with a rewrite.
3. Keep C, existing ESP-IDF components and board presets. Prefer private source files within their owning component. Expose a header only across a real boundary. Keep dependencies one-way. `main` composes the board and services, connectivity owns address state, features own their results, transports own framing and authentication. No generic event framework, universal driver interface, new board or protocol changes outside task 2A.
4. Make each change independently revertible. Outside the specified corrections and delivery changes, preserve return values, retry timing, task context, queue limits, callback order, security, diagnostics visibility and recovery paths. Build affected presets and rerun the same tests. If verification fails, fix or back out just that change before moving on.
5. Hand off the commit or diff, affected specs, exact commands and results, size deltas, unresolved observations and device cases still unrun. Never report a source review as a hardware pass. Do not commit credentials, real packet captures, generated build trees or unrelated handovers.

Run 0 first. Run 1 and 2 separately before structural edits. Implement 2A before broad cleanup so every later extraction has a phone-visible regression test. Then run 3–10 in order by default. Within 6 LLDP and PTP have independent owners. Avoid concurrent edits to `ble_gatt.c`, `main`, shared headers or build manifests. A dependency or configuration change always needs all three builds.

## 0. Establish the baseline

At the baseline there was no tracked project test harness. The refactor adds `sh tests/run.sh` and records [build results and remaining checks](verification.md). Use an ESP-IDF 6.1 environment matching the target lock files. Run in a clean checkout with Git metadata and fresh preset build directories to avoid cached menuconfig masking missing defaults. Do not delete the user's working builds. From the repository root run the following.

```sh
git rev-parse HEAD
git status --short
idf.py --version
idf.py --preset default build
idf.py --preset dev-ws-s3-eth build
idf.py --preset dev-ws-p4-eth build
idf.py --preset v0.67-YB build
git diff --check
```

Record actual tool version, generated targets, partition offsets, bootloader rollback, console settings, component lists, dependency lock diffs, image bytes, free OTA space and static DRAM from build output and `idf.py --preset PRESET size`. The last build checks the alias and switching back. Where hardware is available record boot and link logs, console list, a paired v2 snapshot, capture counters and OTA status. Inspect the matching physical revision before flash. Preserve populated devices and their NVS. Use recoverable test units for fault injection.

Capture the [phone timing baseline](../specs/companion.md) before task 1. Include boot with cable, hot plug and manual rerun. Trace measurement readiness, report revision, first descriptor, completed download and first rendered result per family. Include chunk restarts and failures. Recheck after the two fixes to separate their impact from task 2A. The companion source is outside this repository. A BLE test client can verify delivery and decode. Mark actual rendering unverified until tested with the app.

Start with deterministic inputs from the two fix specs. Use ESP-IDF Unity component tests with a small test app where lwIP, FreeRTOS or NVS matters. For isolated codecs, a host assertion test using production functions and fixed vectors suffices. Choose one suitable runner per case and document an exact rerun command alongside the tests. Keep test sources out of production builds. Use a controlled LAN and synthetic DNS, DHCP, HTTP, ICMP and PTP responses for expected outcomes. Public internet availability is unsuitable as a pass criterion.

**Exit** — Reproducible build matrix and baseline observations with known failures identified. If a preset already fails, isolate its cause and record it before changing shared code.

## 1. Correct DHCP option 114

`lwip_dhcp_on_extra_option` requires `copy_len == len` to match a 36-byte marker after copying at most 32 bytes. Prove the unrestricted case fails on the original code. Compare the full value at the pbuf offset only for the exact length, using a bounded lwIP pbuf operation that handles chained buffers. Keep display truncation and the 16-entry limit independent of classification. Keep captive precedence across repeats and the existing reset points.

Use a consistent copy in `netdiag_detect_captive_portal` instead of reading fields through a mutable pointer. Reuse `connect_copy_dhcp_detail`. Check the worker stack impact. Test split buffers, bad lengths, a shared 32-byte prefix with differing suffix, repeats, full option list, reset and absence. Assert the raw option bytes and both HTTP call counts. Both families of boards must pass. Commit this fix alone.

## 2. Correct ping lifetime

`ping_target` stores caller-provided output in an asynchronous session. `netdiag_run_once` and `netdiag_run_ipv6` pass addresses inside automatic reports. Force an early captive exit and a slow IPv6 completion. Demonstrate premature publication or an outstanding write without relying on a crash.

Keep ESP-IDF `esp_ping`. Give each in-flight session owned results and an explicit completion signal. Keep concurrent launches, separate family generations and early-exit semantics. Collect completed results before final publication or leaving a pass. Give task 2A access to each completion independently of slow HTTP and socket operations. Eliminate the fixed three-second wait as a completion mechanism. Bound waits using the actual session config. A timeout or cancellation cannot release memory that a later callback may still access. Check `esp_ping_stop` and `esp_ping_delete_session` semantics in the pinned SDK. Never block its callback waiting for the worker.

Exercise DNS failure, allocation, create and start failures, no replies, callback racing cancellation, address loss and repeated passes. Assert exactly one cleanup, no stale write, correct metrics and no session growth. Commit independently of task 1.

## 2A. Deliver useful results while tests run

Treat this as a user-visible change. Keep it separate from structural cleanup. Start with a failing [companion acceptance case](../specs/companion.md) that holds a slow test open after a faster one completes. Record what the client can actually decode. Keep each step buildable.

1. **Agree on the contract.** Reproduce the v2 stale-revision failure under continuous PTP and MTR traffic. Review the [Report v3 contract](handover.md) with the app team. Freeze discovery, security, framing, section schemas, context IDs, progress states, recovery and invalidation using common byte fixtures. Record the agreed version in the affected specs. Plan a matched release and rollback. No dual publishing or fallback decoder.
2. **Generate and test the wire contract.** Pin the nanopb encoder and generator to 0.4.9.3. Check in bindings so firmware builds stay offline after IDF dependency resolution. Use a single bounded scratch area in the report worker and compare serialized bytes by length and content. Keep explicit presence for optional zeroes. Test maximum arrays, embedded NULs, failed encoding, an independent protobuf decoder and every section. Retain the BLE header, independent revisions, refresh writes and authentication checks.

   **Protect report transfer before increasing publication frequency.** In `ble_gatt` implement the agreed encoder and delivery path separately from network code. Prioritize a secure initial sync, changed connectivity, invalidation and ready measurements. Bound memory, coalesce updates by section and keep in-flight bytes stable. Test refresh, backpressure, saturated queues, stale work, disconnect and reassembly under PTP and MTR load at MTUs 23 and 517. Prove an unrelated update cannot invalidate a download.
3. **Publish measurements independently.** Publish the current link and address IDs with connectivity changes, including driver enablement changes without carrier. Give each family pass its own start time and run ID. Distinguish waiting, running, completed, failed and skipped tests at the source. In `netdiag` use the task 2 completion path and the existing report callback. Merge a finalized result into the latest family snapshot under the publication lock, check generation and pass ownership, then signal outside the lock. Never read BLE state or encode protobuf in network callbacks. A synchronous HTTP call must not hold up an already completed ping. Cover early portal exit, pending results and terminal publication with deterministic fixtures.
4. **Remove cross-family delays.** The current single worker can leave IPv6 waiting behind the entire IPv4 pass. Use the simplest bounded scheduling change that passes both delayed-family tests. Keep one in-flight pass per family, preserve trigger coalescing, check shared resolver and socket budgets and ensure independent completions cannot erase one another. Measure additional stack and heap on both S3 builds. No extra tasks on P4 solely for BLE.
5. **Show route progress.** Reuse `publish_report` for completed traceroute prefixes. Preserve `complete_report` as the owner of the inactive transition. Compare the final hop list with baseline. Keep MTR rounds intact.
6. **Verify the phone experience.** Replay the shared fixtures against the companion decoder. Then test the matched pair against the [display rules](../specs/companion.md). Verify finished tests render while the family remains pending. Exercise reconnect and invalidation mid-transfer. Record missing app or device evidence explicitly.

**Exit** — On matched delayed fixtures both families show useful measurements earlier than baseline and before the respective slow test finishes. Verify link and address visibility, progressive traceroute, final values, terminal delivery, loss and reconnect during chunking. Record median and worst first-result and final times, restart counts and resource cost. Rerun these checks after changes to producers, transport or scheduling.

## 3. Trim unused surfaces and correct build ownership

- Check `netdiag_get_report`, `connect_wait_for_ip`, `dhcp6_proto.h`, `oam_proto.h`, unused TLV formats and the unused `got_current` flag in STUN. Remove only verified dead code, including stale comments, prototypes and tests. Remove `connect_get_dhcp_detail` only after task 1 removes the last caller. If removing the wait API, drop its unused event bit and keep the RA link wait.
- Keep `lwip_dhcp_on_extra_option` even without a direct firmware caller. Preserve the empty `main/lwip_hook_compat.h` while `ESP_IDF_LWIP_HOOK_FILENAME` references it. Check SDK preprocessing before simplifying that override. Keep `diag_cmd_unregister` for failure cleanup. Check target selection before touching the PTP stub or C6 branches. Preserve board pin definitions, Kconfig rename and documented root `sdkconfig` fallback. Review `sdkconfig.old` separately for unique settings before proposing deletion.
- Move implementation-only netdiag headers out of public include paths. Check each `REQUIRES` against types and includes actually consumed from public headers. Use `PRIV_REQUIRES` for implementation dependencies. Declare direct users of OTA, partition, timer, PM, GPIO and SPI APIs explicitly where needed. Keep managed components target-filtered. Remove the cJSON dependency when the last consumer moves to nanopb. Keep the report runtime exclusive to S3.
- Keep the small shared diagnostic registry while both transports depend on it. Correct stale comments about triggers and command availability. Preserve console names, registration order, dispatch return semantics and capture command behavior.

**Exit** — Fresh three-preset builds, no unresolved symbols, identical board selection, hook resolution, command list and boot behavior. Explain each removed public name and any changed lock file.

## 4. Give connectivity one state owner

Separate driver events and administrative operations from DHCP option parsing and IPv6 observation within `connect`. Keep a single authoritative snapshot and one place to invalidate lease and router fields. Preserve separate driver-enabled and carrier states, P4 sleep lock balance, acquisition replay and explicit flush error priority. Check the four listener slots before adding any callback. Avoid subscribing additional consumers when the existing snapshots suffice.

Use ESP-NETIF for public IP and DNS operations where it preserves behavior. Confine DHCP timer field reads, ND6 restart, RA decoding and lwIP address callbacks to the integration code. Move core-owned reads onto the TCP/IP context using the existing `esp_netif_tcpip_exec` pattern. Keep subscriber callbacks outside critical sections and the TCP/IP core. Trace registration versus dispatch, event post failure and invalidation during a scan. ESP events alone do not provide late registration replay.

**Exit** — Replay the connectivity scenarios, including boot with an existing lease, flush during diagnostics, link bounce, absent IPv6, RA expiry and DNS refresh. Compare event order and both report families. Confirm no imbalance in PM locks or growth in sockets after reconnect.

## 5. Separate diagnostic scheduling from measurements

1. Consolidate per-family reset, generation checks and publication in `netdiag`. Preserve task 2A's independent family progress and explicit trigger coalescing. Eliminate repeated field-by-field copies where a family-owned result makes stale publication harder. Preserve the task 2A run IDs, progress states and wire fixtures. Test acquisition and loss during every stage.
2. Compare the two TCP paths and ping/statistics code with shared inputs before consolidating. Retain the 10 ms override and the SDK’s 1000 ms timeout. For STUN measure whether online variance can replace sample storage without changing reported values. Retain the transaction table for late and duplicate replies.
3. Evaluate the installed `esp_http_client` setting `.addr_type = HTTP_ADDR_TYPE_INET6` for the manual IPv6 external-IP request. Preserve the distinct IPv4 and IPv6 response rules, timeouts, redirects, maximum body and failure fields. Share bounded body handling with portal checks only if each policy remains obvious. Keep the existing path if semantics or memory use regress. Do not change endpoints or portal policy.
4. Keep route scheduling independent. Separate packet decoding and PMTU search from socket and raw PCB lifecycle. Use lwIP protocol types, checksums and byte-order helpers where lengths, alignment and byte order match. Retain explicit validation of quoted packets and transaction matching. Do not merge automatic ping with TTL-controlled probes that must decode ICMP errors.

**Exit** — Deterministic pass, portal, STUN, MTU and route fixtures pass for both families. Compare intermediate and final fields, including skipped and failed tests. Check that each family can progress while the other waits for a slow probe. Check simultaneous MTR and automatic probes, socket limits, heap recovery and cancellation latency.

## 6. Isolate LLDP and PTP protocol logic

- **LLDP** — Keep ESP-NETIF L2 TAP and the expiry timer. Separate bounded encoding and parsing from task and neighbor state. If LLDP is the sole TLV user, keep just that format close to LLDP. Retain network byte order, mandatory-field handling and padding. Exercise cable removal while blocked in read and replug with capture enabled. Review suspend/resume lifetimes before changing task signaling.
- **PTP** — Keep CMake-selected backends. On S3 split packet validation, candidate selection and timing arithmetic into testable functions within `ptp_probe`. Leave sockets, timers and publication in the task. Reformat dense state changes as part of each extraction. Check timestamp overflow and stale state transitions. On P4 retain the managed client and hardware clock. Its observation window does not provide S3's continuous report or counters. Do not substitute one backend for the other without proving all behavior.

**Exit** — Compare transmitted LLDP bytes and neighbor updates. Replay timed PTP traces and verify source selection, nullable estimates, age, status and recovery. Confirm P4 manual rerun and S3 BLE update cadence.

## 7. Reduce BLE responsibilities in stages

Work inside `ble_gatt`. Keep one NimBLE host, primary service definitions, handle ownership, security and GAP lifecycle. Extract one item per change and update component sources each time.

1. Inspect the task 2A boundaries first. Keep report encoding on copied inputs separate from fragmentation and refresh handling. Extract only what remains coupled. Compare protobuf fixtures and decoded results for fixed inputs. Preserve revision ordering, stale rejection and bounded transfer behavior. Never hold a spinlock while allocating or sending.
2. Extract identity validation and persistence, then parsing and dispatch. Preserve load before LLDP, NVS keys, bond handling, rollback attempts, service discovery and ATT mappings. Validate write lengths before conversion. Keep synchronous command rejection where clients depend on it.
3. Keep a single owner of connection flags and generation. Share secure-connection checks with OTA only if dependency direction stays acyclic. Test connect/encryption/subscription permutations, stale queued work, reset and reconnect. Keep report and stream handlers separate.
4. Measure before optimizing. The v2 baseline reserves 73728 bytes for three 24576-byte JSON buffers before the cJSON tree. Compare against task 2A measurements. Compare heap, largest block, stack and encode duration under full reports and capture. Try reusing already-owned serialized bytes only if previous-data comparison stays exact and the cached revision stays readable throughout refresh. No hash-only equality or unbounded allocation. Measure encoded bytes and notifications on the same fixtures, including zero-valued results, against the JSON baseline.

**Exit** — Both S3 profiles pass byte fixtures and real paired refreshes, notifications, settings and reconnect. Test MTUs 23 and 517, event queue pressure, maximum report and failed encoding. Replay progressive snapshots under continuous updates and verify that the phone finishes downloads. Check P4 still builds without new BLE linkage.

## 8. Separate capture transport from the data path

Consolidate RX and TX admission and accounting in `capture`, retaining the TX session check across the original transmit call. Keep L2 TAP order and buffer ownership. Verify installed `esp_eth` APIs against the full RX and successful-TX requirement before replacing the MAC hook. A filtered TAP alone cannot demonstrate that coverage.

Move status, record and fragment encoding and the stream worker out of the main GATT file into a BLE-private source. Keep hardware hooks free of blocking sends and dynamic allocations. Preserve generation checks, bounded backpressure and accounting of pending records. Measure queue drops separately from transport discards.

**Exit** — Reassemble synthetic sessions at both MTUs and compare every counter. On S3 stress queue pressure, LLDP, replug, stop and reconnect during retries. Compare forwarding, first-result timing and completed report downloads with capture disabled and enabled.

## 9. Protect OTA and boot recovery

Freeze wire vectors first. Separate ATT validation and queue admission, worker-owned flash state and compressed block decoding within `ble_ota`. Keep raw and compressed modes on the same ordered worker. Test enqueue rollback and resume barriers before moving any state. Document which task owns each cursor. Keep ESP-IDF app-update and partition APIs, PSA hashing and ROM miniz. Preserve flash readback, declared size limits, metadata matching and explicit activation.

Keep pending verification in the startup path. Review the split between returned errors, ignored PTP startup errors and internal fatal checks. Changing what blocks validation changes installed-device behavior and needs a separate owner decision. Do not alter partitions, flash settings, security policy or NVS. Stage raw and compressed changes independently.

**Exit** — Run both OTA checklists including corrupt input, allocation pressure, queued writes across disconnect, activation and forced rollback. Require a recovery-capable S3 unit before declaring boot safety verified. Confirm the same identity and successful bonded access after restart.

## 10. Integrate and hand back

- Keep `app_main` a readable sequence of startup dependencies. Preserve target-specific LLDP ordering, capture installation before traffic and OTA deadline. Avoid merging board-specific wiring for the sake of reducing files.
- Repeat task 0 from a fresh checkout. Compare baseline and final sizes, stack high-water marks, heap and largest block, boot timing, probe timing, BLE report latency and capture loss on equivalent traffic. Require explanations for regressions. Confirm both S3 images fit one OTA slot and boot with rollback enabled.
- Exercise the [coordinated cutover and rollback](handover.md) including cached discovery, mismatched versions and retained bonds. Attach the [companion acceptance results](../specs/companion.md) for both S3 profiles. Show baseline and candidate times to first useful IPv4 and IPv6 results separately from final times. A successful firmware build or notification submission alone cannot close this gate.
- Run each spec's acceptance cases on the applicable boards. Include combined loads, repeated link cycling and recovery after partial initialization. Record board, commit, test input, expected and actual output and any unverified hardware cases. Keep repeatable tests and concise build and recovery instructions in the repository.
- Link the maintained specs from the README and reconcile overlapping historical guidance with the owner before retiring it. Limit behavior changes to tasks 1, 2 and 2A.

## Observations requiring characterization, not silent fixes

The IPv6 PMTU floor can take the adjacent-bound success branch after a matching rejection. S3 PTP tracks receive age independently from Announce expiry. LLDP text originates on the wire and may not be valid UTF-8. Partial startup cleanup and capture hook installation need fault tests. Record outcomes and isolate any proposed behavioral change. A failing characterization is not permission to change the protocol.
