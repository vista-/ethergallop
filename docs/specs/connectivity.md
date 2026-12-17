# Ethernet, DHCPv4, SLAAC and router discovery

Both boards start Ethernet enabled. Driver enabled, carrier, IPv4 lease, link-local IPv6 and usable IPv6 are independent facts. The [v2 report](report.md) exposes carrier but omits administrative state. The [v3 contract](../refactor/handover.md) exposes both. Publish a successful enablement change even without a carrier transition. A failed operation leaves the previous state intact. Never infer carrier from a successful start request.

## Transitions and delivery

- On carrier, log negotiated speed and duplex, clear prior lease validity, option history and IPv6 observations, request link-local IPv6 and announce link up on change. On P4 allow automatic light sleep with tickless idle when unplugged and hold a no-light-sleep lock while connected. S3 has no such policy.
- On Ethernet IPv4 acquisition, atomically publish lease and mark IPv4 available before signaling `GOT_IP`, including renewals delivered by the stack. The baseline listens to Ethernet got-IP only. For v3, on an ESP-IDF Ethernet lost-IP event for the active interface, withdraw an existing IPv4 lease and its results. Preserve carrier and IPv6. Ignore duplicate loss after disconnect or flush.
- On disconnect or successful administrative stop, invalidate both families, clear DHCP and router observations, clear wait flags, announce `LINK_DOWN` if state changed, then `IP6_LOST`. Consumers must tolerate repeated loss. A flush signals `IP_LOST` without inventing link loss.
- Support the four current listeners (LLDP, diagnostics, PTP, S3 BLE). Registration replays active link, IPv4 and usable IPv6 in that order. Publish stable copies before callbacks, release locks first, keep subscriber work outside the lwIP core. Preserve the immediate replay even if events occurred before registration. Do not lose link-up across boot or registration.

On S3, publish link, IPv4 lease, IPv6 address, router and DNS changes to the [companion app](companion.md) independently as they arrive. No diagnostic completion or second address family is required. A dropped or flushed address must invalidate related results even if an earlier snapshot is being downloaded.

## DHCP

Capture ordered options delivered by the lwIP extra-option hook, including repeats. Keep the first 16, original lengths and first 32 value bytes. Accumulate until reset, including across offer and ACK. Preserve observations when publishing the lease. Copy IPv4 address, gateway, netmask, IPv4 DNS slots and offered lease, renewal and rebind seconds. Unknown timers are zero. Missing DNS is empty.

**Approved correction** — Classify option 114 independently of display truncation and slot capacity. Exactly the 36 bytes `urn:ietf:params:capport:unrestricted` mean unrestricted. Any other present value means captive. Captive wins across repeats until reset. Never dereference a supplied URI. Baseline compares at most 32 bytes and therefore misclassifies the unrestricted value. Keep the 32-byte report limit. See [portal detection](portal.md).

## IPv6

Enable autoconfiguration and stateless DHCPv6. Observe valid-address transitions and rescan the interface. Select the first link-local and first address classified as `ESP_IP6_ADDR_IS_GLOBAL` by ESP-IDF. Only the latter qualifies for IPv6 diagnostics. Announce acquisition or loss on address changes and refresh observers on detail changes. Clear dynamic observations on disconnect while retaining the DHCPv6 enablement state.

Observe ICMPv6 router advertisements independently of address assignment. Require a complete IPv6 packet within the 1500-byte receive buffer, direct ICMPv6 next header, hop limit 255, valid payload length, link-local source, matching interface scope, RA type, code zero and valid pseudo-header checksum. Ignore malformed, unrelated or down-link observations.

Each accepted RA sets `ra_seen` and updates the managed and other flags independently of gateway selection. Keep the latest flags and seen state until reset. Refresh IPv6 DNS from the resolver even on the one-second receive timeout. A socket creation failure ends RA observation without taking down Ethernet.

Track one default router for the connectivity report and gateway ping. A positive router lifetime selects the advertising link-local address and interface, records the advertised lifetime and refreshes the monotonic expiry deadline even when the fields are unchanged. A zero lifetime withdraws only the matching address on the same interface (RFC 4861 §6.3.4). Other withdrawals leave the selected router and its deadline intact. Matching withdrawal or expiry clears validity, address, scope and lifetime.

## S3 controls

Serialize administrative operations. Reject unavailable or overlapping operations. `link_set 0` stops and clears state even without a disconnect event. `link_set 1` starts without waiting for carrier. Repeating the enabled state succeeds. Driver failure leaves the requested state unapplied.

`dhcp_flush` requires carrier. Invalidate dynamic IPv6 slots above zero, retain link-local and static addresses and restart neighbor discovery. Attempt DHCP stop even on IPv6 failure. If stopped or already stopped, zero IPv4 configuration, publish loss and attempt DHCP restart even if clearing failed. Return IPv4 error first, otherwise IPv6 error. Addresses return through normal events.

**Acceptance** — Test delayed cable, boot with carrier, lease renewal, full option list plus 114, repeated flush, driver error and rapid unplug during acquisition. Verify link-local only, ULA classification, global loss without IPv4 loss, malformed RA, lifetime withdrawal, scoped gateway and DNS arriving after RA. Check P4 sleep and wake on hardware.

The v3 [options section](../refactor/handover.md) carries raw bytes and original lengths. Preserve order, repeats and byte zero. Keep option 114 classification independent of display truncation.

Evidence — `components/connect/connect.c`, `components/connect/include/connect.h`, `sdkconfig.defaults`.
