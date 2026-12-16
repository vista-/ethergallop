# Captive portal detection

The IPv4 pass classifies access after starting the gateway ping. Use a consistent [DHCP snapshot](connectivity.md). No credentials, browser interaction or requests to discovered URLs.

1. Option 114 present overrides HTTP. Return `notDetected` for the exact unrestricted marker alone, otherwise `detected`. This includes the approved correction described in connectivity.
2. If absent, GET `http://captive.apple.com/hotspot-detect.html` and expect `<HTML><HEAD><TITLE>Success</TITLE></HEAD><BODY>Success</BODY></HTML>`.
3. Unless already detected, GET `http://www.msftconnecttest.com/connecttest.txt` and expect `Microsoft Connect Test`.

Each probe uses a 5000 ms timeout and disables redirect following. Accumulate at most 96 body bytes. Require status 200, no truncation and exact bytes after trimming trailing space, tab, CR and LF. A completed unexpected response, including redirect, short-circuits to `detected`. A transport or client failure leaves the outcome `unknown` unless another probe detects a portal. Two matches give `notDetected`.

Expose completed gateway measurements during slow HTTP probes. Publish a definitive verdict immediately using [pending family updates](diagnostics.md). Only `detected` skips remaining IPv4 tests. Publish the completed family with skipped metrics clear. IPv6 remains independently eligible.

**Acceptance** — Exercise exact, prefixed, truncated, empty and repeated 114 values with zero HTTP calls. Split expected bodies across chunks. Test redirect first, mismatch second after timeout, leading whitespace, trailing newline, oversized body and both probes offline. Assert call order and whether TCP runs.

Evidence — `components/netdiag/captive_portal.c`, `components/connect/connect.c` and [research note](../../captive-portal-research.md).
