# On-demand ping, traceroute and MTR

Both builds start the worker. Only S3 has the [BLE command surface](ble.md). These requests are independent of automatic diagnostics. One request may be queued or running at a time. Reject busy requests without replacing current results. A successful enqueue publishes an empty active result with mode and target immediately. On completion clear busy and stop flags, publish inactive and retain the result until replaced.

Use a 1–253 byte host of printable non-space ASCII (0x21–0x7e). Resolve once per job with unspecified family. Prefer the first IPv4 result, otherwise use the first result if IPv6. Send eight-byte raw ICMP echo with per-probe TTL or IPv6 hop limit. Match identifier and sequence on echo and quoted requests in ICMP errors. Ignore malformed and unrelated responses. Use monotonic RTT in ms, one-second reply deadlines and 50 ms receive wait slices for interruptible operations.

| Command | Behavior |
| --- | --- |
| `ping HOST TTL` | One probe, decimal TTL 1–255, one hop even on resolution failure. Cannot be stopped. |
| `traceroute HOST` | One at each TTL 1–64 sequentially. Continue after timeout or TTL exceeded. End on echo, destination unreachable or local error. Publish each finalized hop as a growing prefix while active. Publish inactive on exit. |
| `mtr HOST` | Repeat rounds starting at TTL 1 through 30. Space probes across one second, collecting replies while sending, then collect for up to another second. Replace hop samples each round. Trim to the first echo or unreachable TTL and use that bound next round. Without a terminal hop return to 30. Publish each completed round active. |
| `stop` | Request asynchronous cancellation of active MTR only. Reject while idle, pinging or tracing. Disconnect requests the same cancellation for active MTR. Retain the last completed round, or zero hops if none finished. A local error ending a round still carries its error code. |

`routeProbe` in [report v2](report.md) has string `mode` (`ping`, `traceroute`, `mtr`), `target` and `family` (`ipv4` or `ipv6`, `unknown` before resolution), boolean `active`, numeric `round` (MTR starts at 1), `errorCode` and ordered `hops`. Each hop has numeric `ttl`, `rttMs`, `errorCode` and string `responder`, `status`. Status values are `echoReply`, `ttlExceeded`, `destinationUnreachable`, `icmpError`, `timeout`, `sendError` and `resolveError`. Resolution errors for trace/MTR can have no hops. Preserve numeric resolver and socket errors.

The baseline publishes traceroute at dispatch and completion. The [companion requirement](companion.md) adds intermediate snapshots. In the [v3 contract](../refactor/handover.md), associate each route with its originating link and job. Repeated jobs for the same target have distinct run IDs. Once the originating link changes, withdraw the job and end interruptible work at its next cancellation check. A new offline job can report a local error using link ID zero. Never revive that job after another carrier cycle. Include a timeout only after its deadline. Never publish preallocated or in-flight hops as failures. Coalescing adjacent hops is fine. Preserve the final list and error code even if the terminal hop and completion share a revision.

**Acceptance** — Test TTL 0, 1, 255, 256, overflow, whitespace, longest host, busy and idle stop. Replay dual-stack DNS, timeout then success, delayed previous-round replies and changing terminal TTL. Hold a later hop and verify the first completed hop renders while the trace is active. Check active and final reports on disconnect and immediate reuse after completion.

The v3 route section uses ordered repeated hops and enums for mode, status and family. Preserve signed resolver and socket errors.

Evidence — `components/netdiag/{route_probe.c,include/route_probe.h}` and `components/ble_gatt/ble_gatt.c`.
