# Companion app responsiveness and progressive reports

On both S3 boards, users must see useful results while the tester is still working. This is a release criterion for the firmware refactor. The phone app lives outside this repository. The display rules below give app developers and firmware testers the same acceptance criteria.

## What the user should see

In expanded tester details, show **Ethernet MAC** directly below Firmware. Format the [six Identity bytes](report.md#ethernet-mac) in lowercase with colons and leading zeroes. Keep the row visible without Ethernet carrier. Omit it when older firmware supplies no MAC.

| Moment | Required visible behavior |
| --- | --- |
| Secure connection or reconnect | Show Ethernet state and identity as soon as each arrives. Distinguish a disabled interface from missing carrier. A pass already in progress includes results collected so far. No manual rerun. |
| Cable inserted, DHCP delayed | Show carrier first. Add LLDP neighbor, address, router and DNS details independently as each becomes available. Do not block the connection panel on a diagnostic pass. |
| Automatic or requested pass | Show which family is pending. Populate individual test rows as usable results arrive. Keep the other family's valid results visible. |
| Slow or failing network | Retain measured results while other tests wait or time out. Show a detected portal promptly. Distinguish skipped tests from completed tests reporting failure. |
| Traceroute | Show the growing path, including real timeouts. Keep it active until the terminal result. MTR displays completed rounds. |
| Address or carrier loss | Withdraw affected live values promptly. Unaffected results remain usable. A later callback from the previous network must never restore old values. |
| BLE loss | Mark the display disconnected. Discard in-flight chunks. On reconnect establish security and refresh the current report before treating cached results as live. |

## Target settings

Show **IPv4 ping**, **IPv6 ping** and **DNS/TCP :80 test target** using [Identity values](report.md#diagnostic-target-fields). Offer editing only when firmware reports the settings. Send each changed value with its [BLE command](ble.md#diagnostic-target-settings) and check the response independently. Refresh Identity after reconnect. Explain that changes apply on the next pass. Use the existing `netdiag` action for an immediate rerun.

Label results with each family's reported IP and hostname, including port 80 for TCP. Editing a setting must never relabel an earlier run. For older firmware without target fields, use the historical defaults. Update the app before enabling custom targets on testers used with clients that hardcode Cloudflare or Google labels.

## How to interpret a partial result

Use [Report v2](report.md) for the baseline. The [v3 cutover](../refactor/handover.md) replaces each section independently. Match results to the current link, address and run. Clear affected rows on invalidation or a new run. A partial result means a measurement is ready while other work continues. Decode the complete [protobuf Section](../../protocol/report.proto) before rendering. Do not require a previous revision. Respect optional presence, validate the payload choice and clear only the withdrawn section.

- Render [connection](connectivity.md), [LLDP](lldp.md), [PTP](ptp.md), [diagnostics](diagnostics.md) and [routes](routes.md) independently. Update changed values in place. Do not clear the whole view on a new revision.
- In v2, within a `pending` family, show finalized tests with `ran=true`. Treat `ran=false` as unavailable so far. When the family becomes `complete`, a false flag means no result was produced. A `notApplicable` family has no current usable address. Never present default zeros as measurements.
- In v2, `ran` does not imply success. Use `ok` where present and actual sent/received counts for loss. With zero replies, do not show zero millisecond latency as a successful response. Portal `unknown` is inconclusive and cannot distinguish an unfinished check from an inconclusive one.
- In the v3 contract, show `waiting` and `running` as progress, `done` as an observation and `failed` or `skipped` with its reason. A completed loss measurement remains useful. Only show a portal verdict once classified. A new family run leaves the other family's results intact.
- Expect skipped, duplicate and coalesced revisions. A command acknowledgement or descriptor alone is insufficient to show a measurement. A client joining halfway through must be able to render the next valid snapshot without seeing the pending transition.

## Timing baseline and release criteria

The owner observes IPv4 reports at about **4 s** and IPv6 reports at about **8 s** from the start of tester uptime. Both use the same origin. These are approximate observations of existing behavior. Reproduce the baseline on each S3 profile and use matched measurements for comparison. The v2 JSON `uptimeS` field records whole seconds at pass start and cannot measure delivery latency.

- Record cold start with cable attached and a previously bonded phone reconnecting. Use a common external timeline for boot and phone display when available. Otherwise record device uptime at submission and phone-relative reconnect and render intervals separately. Also test hot plug and manual rerun with the phone already connected. Never compare cold and warm runs as equivalent.
- Measure each family separately. Track first visible address, first completed measurement shown, and final report. If the baseline only shows measurements on completion, use that time for its first measurement. Record whether each result appeared while pending. A spinner, a pending flag, a BLE write acknowledgement or an unread descriptor does not count as a measurement.
- Compare repeated runs of the matched baseline and candidate firmware/app pairs. Record both builds per pair. Keep board, phone, MTU, network responses and competing traffic fixed. Record sample count, median and worst case, including missed deliveries and chunk restarts. Require earlier median time to first useful measurement for both families on the delayed fixtures and visible progress before the slow test finishes. Check final delivery time too. Investigate any regression before accepting the change.
- A fast pass may go straight to complete. Never delay it to manufacture an intermediate screen. A slow or absent IPv4 service must not prevent a ready IPv6 measurement from reaching the phone, or vice versa.

## Acceptance

Use a controlled network. Keep the phone securely subscribed before starting the timed action. For each case record the action, first meaningful status, first usable result, subsequent progress and final display. On the phone use one monotonic clock for user action and render. For firmware traces separately measure event, publication, encoding and BLE submission. Correlate by revision, including section and run where present. Never subtract unsynchronized phone and device clocks.

1. Withhold DHCP after link-up. Verify link and injected LLDP appear before releasing DHCP. Then supply a lease and hold back portal HTTP responses. Verify the lease and a completed gateway ping appear while HTTP is waiting.
2. Trigger `netdiag` with responsive pings and TCP, then delay STUN or PMTU. Check a pending snapshot with real results on the phone before releasing the slow test. Repeat for IPv6 with PMTU delayed. With both addresses ready, hold IPv4 STUN and verify a measured IPv6 result appears during that hold. Reverse the families by starting IPv6 alone, holding its PMTU check and then supplying IPv4. Verify the final result matches the measurements and preserves the other family.
3. Return a portal redirect, then repeat with address loss during a pass. Check skipped fields, finality and invalidation. On a long trace, resolve the first hop and delay later hops. Verify the first hop appears while active.
4. Force chunking, keep PTP and MTR producing updates and verify a sustained download completes and subsequent updates arrive. Repeat with capture pressure, an abandoned download, stale data, a dropped notification and reconnect mid-pass. Include MTUs 23 and 517. Use deterministic test doubles to hold a stage open when a real probe would time out before a full transfer. On hardware preserve probe deadlines and record when transfer time exceeds the available window.

Evidence — `components/netdiag/netdiag.c`, `components/netdiag/route_probe.c` and `components/ble_gatt/ble_gatt.c` establish the baseline. In-pass delivery and phone-visible timing are refactor requirements.
