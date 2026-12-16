# STUN UDP loss and latency

The non-captive IPv4 path measures UDP delivery using STUN Binding requests to `stun.cloudflare.com:3478`. This test reports packet statistics. Public address lookup is [separate](diagnostics.md).

Send up to 100 requests with independent 96-bit transaction IDs. Use network byte order, Binding request type 0x0001, zero attributes and cookie 0x2112A442. Wait up to 200 ms per probe with a 10 ms gap between probes. Check link before continuing. Resolve, allocate and open the socket before reporting a run. Clean up on all exits.

Match Binding success 0x0101 with the cookie and a sent transaction ID. Count a transaction once. Accept a late match during another receive window. Ignore unrelated or duplicate responses. Measure RTT from that transaction's own send time. Count an arrival as out of order if its sequence is below the greatest sequence already received.

Count every send attempt, including local send failures. Report attempts, unique replies, out-of-order count, loss, percentage out of order among replies, RTT extrema, mean and jitter using [ping conventions](diagnostics.md). No replies with a positive send count means 100% loss and zero latency statistics.

**Acceptance** — For four sends and replies 2, 1, 2, 4 expect three unique replies, one out of order, 25% loss and about 33.33% out of order. Exercise link loss, mismatched cookie, short header, no reply, resolver failure and allocation failure.

Evidence — `components/netdiag/stun.c` and `components/net_headers/include/stun_proto.h`.
