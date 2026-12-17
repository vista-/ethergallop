# Path MTU discovery

Measure the largest confirmed complete IP packet in bytes within the tested range. A missing reply never establishes a smaller MTU. Report v2 exposes `ran`, `ok`, `pmtu` and numeric `error`. The [v3 contract](../refactor/handover.md) replaces `ran` with explicit test status. Use the MTU only on success. Never consume traffic owned by another diagnostic.

## IPv4

With an IPv4 source on `ETH_DEF`, send ICMP echo to `1.1.1.1` with DF set. Use the netif MTU capped at 1500 for the upper test and 68 for the floor. Use one randomized IP identification per pass, echo identifier equal to that ID, a fresh sequence per attempt, and payload beginning with big-endian 32-bit `0x504d5455` and 32-bit size. Use TTL 64 and wait 600 ms per attempt with two timeout retries.

Validate outer IPv4 version, lengths, protocol, destination and both checksums. Echo reply must have code zero, correct source, ID, sequence, exact total size and payload marker and size. For destination unreachable code 4 validate the quoted IPv4 header, checksum, addresses, protocol, DF, ID, total size and echo request type, code, ID and sequence. Ignore unrelated packets. Read the next-hop MTU only after matching.

Require a successful floor. An echoed ceiling finishes immediately. Otherwise require matching fragmentation-needed evidence. Maintain a known passing low and exclusive high. A useful hint from 68 up to but excluding the failed size narrows high to hint plus one. Try the integer midpoint, moving low on echo and high on matching failure. Stop at adjacent bounds or fail after 12 midpoint probes. Preserve raw PCB setup, send and removal on the TCP/IP core and protect callback lifetime through teardown.

## IPv6

Send ICMPv6 echo to `2606:4700:4700::1111` without local fragmentation. Test 1280 then 1500, then bisect, at most 12 probes total with 1 s each. Allow raw ICMPv6 or a prefixed IPv6 header. Bound traversal of hop-by-hop, routing, destination and fragment headers, including inside quotations.

Match target source, identifier, sequence and `0x56364d54` payload marker on echo. Packet Too Big must quote IPv6 to the target and the correct ICMPv6 echo request ID and sequence. Ignore MTUs exceeding 16 bits. Values below 1280 or above the attempted size give `EPROTO`. Narrow high to at most the failed size or a smaller hint plus one. Timeout gives `ETIMEDOUT`. Preserve the baseline order of the adjacent-bound and floor-failure checks when characterizing contradictory hints.

**Acceptance** — Replay full-size success, known 1400-byte path, zero IPv4 hint, lost ceiling, wrong transaction, bad checksum, short quotation and nested extension headers. Check upper bounds and attempts. Run alongside route probes and verify no cross-matches. Record the IPv6 floor rejection case separately because the baseline can return success when high collapses onto low.

Evidence — `components/netdiag/pmtud.c` and `components/net_headers/include/icmp_proto.h`.
