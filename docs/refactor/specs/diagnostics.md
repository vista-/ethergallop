# Automatic dual-stack diagnostics

Both boards retain the latest results independently for each family. Print results locally. On S3, the baseline also exposes them via [Report v2](report.md). `complete` means the pass ended, including partial failure or portal detection. The baseline `ran` flag does not reliably distinguish missing results from setup failures and never guarantees a reply. The [Report v3 contract](../handover.md) records each test's progress and outcome explicitly.

## Scheduling

The baseline coalesces pending trigger bits in one worker. On IPv4 acquisition it runs IPv4 and then IPv6 if available. Usable IPv6 acquisition requests IPv6. `run netdiag` and BLE `netdiag` request both. It currently processes pending IPv6 loss before IPv4 work and IPv6 work last. The refactor retains loss priority and allows independent progress as described below. No periodic rerun is implied.

IPv4 requires carrier, an acquired address and a nonzero address on `ETH_DEF`. IPv6 requires the global address selected by connectivity. At family start record uptime (whole seconds in v2, milliseconds per family in v3), clear that family's metrics and publish `pending` if eligible, `notApplicable` otherwise. Preserve existing completed results for the other available family. On address loss invalidate that family immediately and advance its generation. On publication discard a result if its own generation changed and handle a changed sibling generation explicitly. Retain the latest valid results for the other family. A family that lost its address is cleared and marked `notApplicable`. Link loss invalidates both via [connectivity events](connectivity.md). The STUN loop can stop early on carrier loss. Late completions must never restore obsolete data.

| Step | IPv4 | IPv6 |
| --- | --- | --- |
| Gateway | Ping nonzero default gateway | Ping valid RA source with interface scope |
| [Portal](portal.md) | End IPv4 early on `detected` | No test and no IPv4 veto |
| Public pings | `1.1.1.1` then `google.com` | `2606:4700:4700::1111` then `google.com` |
| TCP | `google.com` port 80 | Same via IPv6 |
| UDP | [STUN loss](stun.md) | Skip |
| Public address | HTTP GET `http://4.ident.me/` | HTTP GET `http://6.ident.me/` |
| [Path MTU](pmtud.md) | IPv4 DF | IPv6 without local fragmentation |

## Required in-pass publication

The baseline publishes pending and terminal family snapshots. During the refactor keep the test order within each family and add these [phone-visible milestones](companion.md).

- Publish `pending` when an eligible family starts. A ready family must be able to make progress while its sibling waits for slow network I/O. Preserve coalescing of repeat requests and avoid two simultaneous runs of the same family. Account for sockets, stack, heap and callbacks under dual-stack load.
- Publish each finished ping, including the gateway while the portal check is outstanding. Publish the portal decision as soon as known. Before slow STUN or MTU work finishes, earlier results such as TCP must already be available. Publish STUN statistics, external address and PMTU when each finishes. Coalesce closely spaced completions without waiting for the pass to end.
- Keep the family `pending` and expose only finalized per-test results. Publish test progress separately from finalized measurements. Preserve distinctions between failed setup, skipped tests and measured loss. Never copy a callback's partially written counters. An inconclusive portal remains `unknown`. Keep earlier results from the same pass in later snapshots.
- Merge only the publishing family's current-generation changes into the latest snapshot. Never overwrite newer sibling progress with the copy taken at pass start. Ignore completions from a superseded pass or address. Invalidate lost addresses immediately. In v2, `uptimeS` records the latest family start. In the v3 contract, keep each family's start time and run ID stable throughout that pass.
- Publish `complete` only after collecting every started result or resolving cancellation safely. A captive portal still skips later IPv4 tests. Publish the portal verdict even if gateway ping has yet to finish. A completed family can contain skipped or failed tests. The last partial and final result may be one revision if they become ready together.

## Measurement

- Use the selected address family. Ping sends three requests with 10 ms interval, 1000 ms timeout and 64 data bytes. Use actual request and reply counts. Loss is `100 × (sent − received) / sent`. Report minimum, arithmetic mean, maximum and population standard deviation (jitter) of successful RTTs in ms. Empty samples or a zero denominator yield zero. The baseline reports `ran=true` and zero counts on setup failure. Report v3 marks a DNS or setup failure explicitly and omits the counts.
- **Approved correction** — Every started ping must have owned result storage until completion or safe cancellation. Collect results before final publication, including the early portal exit. Baseline starts asynchronous sessions against local variables and only delays 3 s before IPv4 TCP. Neither that delay nor IPv6 work guarantees callback completion. Keep the launch order. Release all resources on setup failure and late completion.
- TCP resolves first and times only the connection attempt in ms. Record port, success and elapsed time even on refused connections. DNS failure skips the attempt. There is no separate application connect deadline in the baseline.
- IPv4 uses the HTTP client's perform result as success and truncates the body to 15 bytes for the report. It does not validate status or address syntax. IPv6 uses HTTP/1.0, four-second send/receive socket timeouts and up to 511 response bytes. Require HTTP/1.x with ` 200 ` present, headers separated from body and a valid IPv6 literal on the first nonblank line. Both are plaintext observations. Do not trust them for identity or authorization.

**Acceptance** — Exercise IPv4 only, IPv6 only, both, no address, missing gateway, DNS failure, TCP refusal and manual retrigger during a pass. Drop each family during the other pass. Delay ping completion past portal detection and past all other IPv6 tests. Confirm every session is freed once and no old result can write into a new pass. Hold each slow stage in turn and check the [progressive delivery cases](companion.md), including sibling progress and a late stale callback. For RTTs 2 and 4 ms with three requests expect mean 3, jitter 1 and loss about 33.33%.

Report v3 uses typed test messages. State controls interpretation of scalar defaults. An unavailable test has no measurements. A valid zero count in a completed test is meaningful. Use presence for start time and portal verdict.

Evidence — `components/netdiag/{netdiag,ping,tcp,ext_ip}.c`.
