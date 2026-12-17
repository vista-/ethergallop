# Flutter app handover (MVP)

## Goal and scope

Build a Flutter app for connecting to an EtherGallop device over BLE, viewing its MVP connection/diagnostic state, and triggering the on-demand `netdiag` pass.

Keep the MVP to:

- Ethernet link and DHCPv4 lease state (`connect`)
- IP diagnostic report (`netdiag`)
- On-demand IPv4 ping, traceroute, and MTR probes (`route_probe`)
- LLDP neighbor information (`lldp`)
- A command trigger routed through the shared `diag_cmd` utility

Do not build PTP screens or protocol support for the MVP. RFC2544 and SFP DOM/DDM have been removed from the firmware.

## Firmware BLE/GATT contract

The ESP32-S3 firmware advertises continuously with GAP appearance `0x0500`. Its default GAP name is `EtherGallop-<last 6 Ethernet MAC lowercase hex>`; a custom name can be set and is persisted across reboot. Names must be valid UTF-8 and at most 31 UTF-8 bytes. The full GAP name remains configured, while the legacy scan response includes the complete name up to 29 bytes or a UTF-8-safe 29-byte prefix marked shortened. The device permits one connection and requires encrypted, authenticated persistent bonding for protected reads and writes. The factory PIN is `123456`; prompt the user to change it during setup.

The custom 128-bit service UUID is `7B9E4D4E-1A6B-4E81-9A6D-454748000001`.

| Characteristic | UUID suffix | Properties |
|---|---:|---|
| Report | `000002` | Read, notify |
| Command | `000003` | Write |
| Report control | `000004` | Write |

The full characteristic UUIDs use the service UUID prefix with the final component replaced by the suffix above (for example, report: `7B9E4D4E-1A6B-4E81-9A6D-454748000002`).

### Device identity and setup

The existing secured Report JSON includes `data.deviceName`, `data.boardVersion`, and `data.firmwareVersion`. Firmware version is the Git tag on the built commit, or `v0.0.0-<Git short commit ID>` for an untagged commit. To refresh these values, write the exact UTF-8 bytes `get_identity` to Command and read the updated Report. The factory PIN is six digits (`123456`); show a setup prompt asking the user to replace it with a personal six-digit PIN.

All Command writes require an encrypted, authenticated, bonded connection. Identity commands are exact UTF-8 writes:

| Write | Effect |
|---|---|
| `set_name <name>` | Save the name and disconnect; reconnect and reauthenticate. The bond remains. |
| `set_pin <six digits>` | Save the PIN, clear all device BLE bonds, and disconnect; pair again with the new PIN. |
| `set_name_pin <name> <six digits>` | Save both values in one NVS commit, clear all device BLE bonds, and disconnect; pair again with the new PIN. |

Names must be nonempty valid UTF-8, at most 31 bytes, with no control characters. In `set_name_pin`, the final space separates the name from the PIN, so the name may contain spaces. PINs must be exactly six ASCII decimal digits; leading zeroes are allowed. Each command defers disconnection briefly so the ATT write can complete. After a PIN change, remove the phone's stale pairing if its OS retains it, then reconnect and reauthenticate before accessing protected characteristics. A maximum-length combined command is 51 bytes, so negotiate an ATT MTU of at least 54 bytes before writing it.

Combined identity acceptance checks: on an authenticated, bonded connection, write `set_name_pin Lab Device 004207`; verify the ATT write succeeds, the link disconnects after the write response, and the device advertises as `Lab Device`. Reconnect and confirm the old bond cannot authenticate, then pair with `004207`. After reboot, verify both the new GAP name and PIN persist. Also verify malformed writes (empty or overlong/invalid UTF-8 name, missing PIN, non-six-digit PIN, or non-ASCII digits) return an ATT error and leave both old values usable. A name containing spaces must be preserved through reboot.

### Report JSON

Small reports are returned directly by Report reads and notifications. Schema version 2 uses this root envelope:

```json
{
  "version": 2,
  "revision": 7,
  "data": {
    "connection": {
      "linkUp": true,
      "ipv4": {"configured": true, "dhcp": {"valid": true, "ip": "192.0.2.10", "gateway": "192.0.2.1", "netmask": "255.255.255.0", "dnsMain": "192.0.2.1", "dnsBackup": "", "leaseTimeS": 3600, "renewTimeS": 1800, "rebindTimeS": 3150, "capportOptionPresent": false, "capportOptionCaptive": false, "rawOptions": []}},
      "ipv6": {
        "configured": true,
        "address": "2001:db8::2",
        "prefixLength": 64,
        "linkLocalAddress": "fe80::2",
        "linkLocalPrefixLength": 64,
        "raSeen": true,
        "router": "fe80::1",
        "routerLifetimeS": 1800,
        "raManaged": false,
        "raOther": true,
        "dhcp6Enabled": true,
        "dnsMain": "2001:4860:4860::8888",
        "dnsBackup": ""
      }
    },
    "netdiag": null,
    "lldp": null,
    "routeProbe": null
  }
}
```

`data.netdiag`, `data.lldp`, and `data.routeProbe` are `null` when unavailable. Link-down clears family addressing, DHCP, netdiag, and LLDP state. All C fields are serialized explicitly; packed structs are not a wire format. Schema version 2 replaces the former flat `linkUp`, `ipv4Configured`, `ipv6Configured`, and `dhcp` fields with `data.connection`.

`version` is the wire-schema version and is `2`; `revision` is an unsigned report revision represented as a JSON number. The `data` object has these fields:

- Connection: `data.connection` contains `linkUp` (Ethernet carrier), `ipv4`, and `ipv6`. `ipv4` contains `configured` and `dhcp`. `dhcp` is null until a DHCPv4 lease exists; otherwise it contains `valid`, `ip`, `gateway`, `netmask`, `dnsMain`, `dnsBackup`, `leaseTimeS`, `renewTimeS`, `rebindTimeS`, `capportOptionPresent`, `capportOptionCaptive`, and `rawOptions`. Each raw option has `code`, `originalLength`, `truncated`, and lowercase hexadecimal `valueHex` (up to 32 captured bytes). `ipv6` contains `configured`, `address`, `prefixLength`, `linkLocalAddress`, `linkLocalPrefixLength`, `raSeen`, `router`, `routerLifetimeS`, `raManaged`, `raOther`, `dhcp6Enabled`, `dnsMain`, and `dnsBackup`. Each prefix length is 64 when its address is available and null otherwise. Empty address/DNS/router strings mean unavailable; `configured` means a usable global IPv6 address is present. `dhcp6Enabled` means stateless DHCPv6 was started, not that a Reply or stateful lease was obtained.
- Netdiag: `data.netdiag` is null before a pass. Otherwise it contains `uptimeS`, `ipv4`, and `ipv6`. Both family objects contain `state` (`pending`, `complete`, or `notApplicable`), `pingGateway`, `ping1111`, `pingGoogle`, `tcpGoogle80`, `externalIp`, and `pmtud`. IPv4 also contains `captivePortal` (`unknown`, `notDetected`, or `detected`) and `stun`. Ping objects contain `ran`, `sent`, `received`, `lossPct`, `rttMinMs`, `rttAvgMs`, `rttMaxMs`, and `jitterMs`. TCP fields are `ran`, `ok`, `port`, `connectMs`; IPv4 STUN fields are `ran`, `sent`, `received`, `outOfOrder`, `lossPct`, `outOfOrderPct`, the three `rtt*Ms` values, and `jitterMs`; both external-IP objects have `ran`, `ok`, `address` and report only their own family; PMTUD fields are `ran`, `ok`, `pmtu`, `error`.
- Family-specific tests: each family's `pingGateway`, `ping1111`, `pingGoogle`, `tcpGoogle80`, `externalIp`, and `pmtud` use that family's IP stack explicitly. `ping1111` targets `1.1.1.1` for IPv4 and `2606:4700:4700::1111` for IPv6. IPv6 `pingGoogle` and `tcpGoogle80` resolve Google as IPv6. IPv6 PMTUD reports full IPv6 packet MTU; both PMTUD searches are bounded to 1500 bytes. A test failure does not change `state=complete`; `ran=false` means the individual test did not run.
- LLDP: `ttlS`, `systemName`, `systemDescription`, `portDescription`, `pvidPresent`, and `pvid`.
- Route probe: `active`, `mode` (`ping`, `traceroute`, or `mtr`), `family` (`ipv4`, `ipv6`, or `unknown` before resolution), `target`, `round`, `errorCode`, and `hops`. Each hop has `ttl`, `status`, `responder`, `rttMs`, and `errorCode`. Status is `echoReply`, `ttlExceeded`, `destinationUnreachable`, `icmpError`, `timeout`, `sendError`, or `resolveError`. Empty `responder` and `rttMs=0` mean no response was captured. `errorCode=0` means no error; nonzero values are the resolver's EAI code or a socket `errno`.

Numeric measurements are JSON numbers. Check each diagnostic `ran` flag before interpreting its result, and check `ok` for successful external-IP and PMTUD results. PMTUD `pmtu` is valid only when both `ran` and `ok` are true; failure is not an estimated MTU.

Connection and diagnostic events publish independently. On link-up, the BLE report publishes link state early; IPv4 lease and IPv6 address/RA/DNS updates publish as they arrive, without waiting for diagnostics or each other. The connection panel must render from `data.connection`, independent of diagnostic state. At a family pass start, the report publishes `data.netdiag` with that family's state pending. IPv4 and IPv6 states are independent. Each family publishes its completed results independently; a family without a usable address is notApplicable. If an address arrives later, firmware can rerun that family's diagnostics. Starting or refreshing one family must preserve the other family's prior completed section until that other family itself starts again. A captive-portal stop can leave a completed family report partial, with later tests marked `ran=false`. A failed individual test can still belong to a family with `state=complete`.

Report notifications therefore commonly progress from connection/link, to lease/address state, to diagnostic pending, then one family completion at a time. An IPv4 refresh does not clear a complete IPv6 section; an IPv6 refresh does not clear a complete IPv4 section. These are separate revisions and can interleave with LLDP or route-probe updates; use revision and the full snapshot as authoritative, not a fixed notification count.

Connection examples (other report fields omitted):

```json
{"version":2,"revision":8,"data":{"connection":{"linkUp":true,"ipv4":{"configured":true,"dhcp":{"valid":true,"ip":"192.0.2.10","gateway":"192.0.2.1","netmask":"255.255.255.0","dnsMain":"192.0.2.1","dnsBackup":"","leaseTimeS":3600,"renewTimeS":1800,"rebindTimeS":3150,"capportOptionPresent":false,"capportOptionCaptive":false,"rawOptions":[]}},"ipv6":{"configured":true,"address":"2001:db8::2","prefixLength":64,"linkLocalAddress":"fe80::2","linkLocalPrefixLength":64,"raSeen":true,"router":"fe80::1","routerLifetimeS":1800,"raManaged":false,"raOther":true,"dhcp6Enabled":true,"dnsMain":"2001:4860:4860::8888","dnsBackup":""}},"netdiag":null}}
```

Family-state examples (diagnostic test fields omitted):

```json
{"version":2,"revision":9,"data":{"connection":{"linkUp":true,"ipv4":{"configured":true,"dhcp":{"valid":true}},"ipv6":{"configured":true,"address":"2001:db8::2","prefixLength":64,"linkLocalAddress":"fe80::2","linkLocalPrefixLength":64,"raSeen":true,"router":"fe80::1","routerLifetimeS":1800,"raManaged":false,"raOther":true,"dhcp6Enabled":true,"dnsMain":"2001:4860:4860::8888","dnsBackup":""}},"netdiag":{"uptimeS":120,"ipv4":{"state":"complete"},"ipv6":{"state":"complete"}}}}
{"version":2,"revision":10,"data":{"connection":{"linkUp":true,"ipv4":{"configured":true,"dhcp":{"valid":true}},"ipv6":{"configured":false,"address":"","prefixLength":null,"linkLocalAddress":"","linkLocalPrefixLength":null,"raSeen":false,"router":"","routerLifetimeS":0,"raManaged":false,"raOther":false,"dhcp6Enabled":false,"dnsMain":"","dnsBackup":""}},"netdiag":{"uptimeS":120,"ipv4":{"state":"complete"},"ipv6":{"state":"notApplicable"}}}}
{"version":2,"revision":11,"data":{"connection":{"linkUp":true,"ipv4":{"configured":false,"dhcp":null},"ipv6":{"configured":true,"address":"2001:db8::2","prefixLength":64,"linkLocalAddress":"fe80::2","linkLocalPrefixLength":64,"raSeen":true,"router":"fe80::1","routerLifetimeS":1800,"raManaged":false,"raOther":true,"dhcp6Enabled":true,"dnsMain":"2001:4860:4860::8888","dnsBackup":""}},"netdiag":{"uptimeS":120,"ipv4":{"state":"notApplicable"},"ipv6":{"state":"complete"}}}}
```

These show dual-stack, IPv4-only, and IPv6-only in order. Full snapshots include every diagnostic field defined above. During a pass, one family may be pending while the other is complete or notApplicable.

IPv6 addressing uses RA/SLAAC and optional stateless DHCPv6 DNS. ESP-IDF/lwIP does not support stateful DHCPv6 address leases; an RA with its managed flag set can be reported, but `data.connection.ipv6.configured` stays false unless another supported source provides a usable address. IPv6 tests can run on an IPv6-only network without a DHCPv4 lease.

PMTUD probes IPv4 ICMP Echo to `1.1.1.1` with Don't Fragment set. On success, `pmtu` is the discovered IPv4 path MTU in bytes: it includes the IPv4 header and excludes Ethernet headers. Read it only when both `ran` and `ok` are true. If discovery fails, `ok` is false and `error` contains the captured failure code; `pmtu` is not a fallback or an estimate. If the test was skipped, `ran` is false and `error` is zero. The search is bounded to standard Ethernet MTU (1500 bytes), so it does not discover jumbo-frame paths.

Acceptance checks: over an authenticated BLE connection, write `netdiag`, then reassemble the resulting Report snapshot if chunking is used and inspect `data.netdiag.ipv4.pmtud`. A 1500-byte path should report 1500; a route with a 1492-byte bottleneck should report 1492, and multiple bottlenecks should report the smallest limit. With ICMP filtered or blackholed, expect `ran=true`, `ok=false`, and an error, with no estimated MTU. With a captive portal detected, PMTUD is skipped (`ran=false`).

`data.lldp` contains the latest neighbor system name, system description, port description, TTL, and optional PVID. The snapshot expires at the received LLDP TTL and is cleared on Ethernet link-down.

### Large-report transfer

When a complete JSON value does not fit, a Report read or notification instead contains a 12-byte binary descriptor: revision (`uint32` LE), reserved index `0xffff` (`uint16` LE), chunk count (`uint16` LE), and total JSON byte length (`uint32` LE). The client requests each chunk by writing exactly six bytes to Report control:

| Offset | Width | Meaning |
|---:|---:|---|
| 0 | 4 bytes | Report revision, unsigned little-endian |
| 4 | 2 bytes | Zero-based chunk index, unsigned little-endian |

The firmware notifies Report with a binary frame: revision (`uint32` LE), chunk index (`uint16` LE), chunk count (`uint16` LE), total JSON byte length (`uint32` LE), then that chunk of UTF-8 JSON. Chunk payload capacity is negotiated ATT MTU minus 15 bytes. Reassemble by index only when all frames have the same revision/count/total length; the total byte count must match `totalLength`. A stale revision or invalid index yields a 12-byte frame with the current revision and `chunkCount=0`; discard it and read the latest Report descriptor again. Notifications must be enabled before requesting chunks.

Reconnect by bonding, then read Report to obtain the current snapshot; do not rely on notifications from the prior connection. Wait for link security to complete before reading or writing protected characteristics. If the connection drops during pairing recovery, reconnect and retry: when firmware detects a missing peer key or NimBLE requests a retry pairing, it deletes only that peer's stale bond and resumes advertising. The next connection can establish a fresh bond and prompt for the passkey. Ordinary disconnects do not clear bonds.

The BLE service uses these transport-independent sources:

- Connection events report link, DHCPv4 lease, and IPv6 address/RA/DNS changes independently; publish each update as received rather than waiting for all address families.
- `connect_copy_report_state()` copies current connection state; link and address-family updates can arrive independently.
- `netdiag_copy_report()` exposes a consistent copy of the last diagnostic pass, and `netdiag_register_report_cb()` signals pending and family-completion publications (including partial captive-portal results).
- `lldp_copy_neighbor()` and `lldp_register_neighbor_cb()` expose and signal the expiring LLDP snapshot.
- `diag_cmd_run("netdiag")` queues a manual netdiag pass and returns immediately.
- `route_probe_ping(host, ttl)`, `route_probe_traceroute(host)`, and `route_probe_mtr(host)` queue one probe, one trace, or continuous MTR. `route_probe_stop()` stops MTR.

### Ping, traceroute, and MTR

The secured Command characteristic accepts these exact ASCII writes. Negotiate an ATT MTU of at least 267 bytes to send the maximum 253-byte DNS name.

| Write | Behavior |
|---|---|
| `ping <host> <ttl>` | Send one IPv4 or IPv6 ICMP Echo probe with hop limit 1–255 |
| `traceroute <host>` | Probe hop limits 1–64 sequentially; stop on Echo Reply or Destination Unreachable |
| `mtr <host>` | Start repeated 1-second probe rounds |
| `stop` | Stop an active MTR |

The existing seven-byte `netdiag` command remains supported. An ATT success means the request was queued, not completed. A second ping/trace/MTR request is rejected while one is active. Results arrive asynchronously in `data.routeProbe` through Report notifications and existing chunking.

Ping, traceroute, and MTR accept IPv4 and IPv6 literals and DNS names. Dual-stack DNS names prefer IPv4; use an IPv6 literal to select IPv6 explicitly. Each probe waits up to one second. Traceroute can take up to 64 seconds when every hop times out; timeouts remain in `hops`. ICMP Time Exceeded replies are reported as `ttlExceeded`, not as Echo Reply or timeout.

MTR sends one probe per hop limit in parallel, then publishes a new Report round every second. Its first round probes hop limits 1–30 to discover the terminal hop, but reports only hops through that terminal hop. Later rounds probe only hops 1 through that hop. If the terminal response is missing in a round, the next round probes through hop 30 again to rediscover a changed route. The first Echo Reply or Destination Unreachable marks the terminal hop. MTR stops when the client writes `stop` or BLE disconnects. Negotiate MTU 517 for fastest large-report transfer.

MTR increments `round` once per published round. Since Report revisions change every second, discard any chunk set whose revision becomes stale and fetch the latest descriptor again.

UART remains available for development: `list` and `run <name>` through `diag_console`.

## MVP data to present

### Link and lease

Use `connect_event_t` semantics for link status:

- `LINK_UP`: Ethernet carrier is up; DHCP/IP may not be ready.
- `LINK_DOWN`: prior IP addressing is no longer valid.
- `GOT_IP`: DHCPv4 lease obtained; IP diagnostics can run.

`connect_dhcp_detail_t` contains `valid`, IPv4 `ip`, `gateway`, `netmask`, `dns_main`, `dns_backup`, lease/renew/rebind seconds, captive-portal DHCP option-114 flags, and up to 16 raw DHCP options. Each raw value is capped at 32 bytes; `len` retains its original wire length. Empty DNS strings mean no IPv4 DNS value was captured. The detail is encoded explicitly by the BLE service. Raw option values are hex-encoded; `originalLength` retains the full DHCP length even when only 32 bytes were captured.

### Netdiag report

`netdiag_report_t` is packed and pointer-free in C, but its C layout is not a wire format. The BLE JSON wire schema is described above. It contains:

| Field | Contents |
|---|---|
| `uptime_s` | Device uptime when this pass began, in seconds |
| `captive_portal` | `UNKNOWN`, `NOT_DETECTED`, or `DETECTED` |
| `ping_gw`, `ping_1111`, `ping_google` | `ran`, sent/received counts, loss, min/average/max RTT, jitter |
| `tcp_google_80` | `ran`, `ok`, port, connect time |
| `stun` | `ran`, sent/received/out-of-order counts, loss, out-of-order percentage, RTT statistics |
| `ext_ip` | `ran`, IPv4/IPv6 success flags and textual address buffers |
| `pmtud` | `ran`, `ok`, `pmtu`, and `error`; path MTU to `1.1.1.1` in bytes, including the IPv4 header and excluding Ethernet headers |

Check each test’s `ran` flag before presenting its values. `ran=false` means the test was not performed, not that it failed. For PMTUD, display `pmtu` only when `ran=true` and `ok=true`; on failure, report `error` and do not present `pmtu` as an estimate. A detected captive portal stops the pass after the gateway ping; the published report is intentionally partial and later test fields remain not run. Unknown captive status does not stop the remaining checks.

The report getter returns the latest published snapshot. The BLE service publishes family results as each family completes, including partial results stopped by captive-portal detection.

## LLDP status

`lldp_start()` sends the configured tester name (default `EtherGallop`) as the LLDP System Name every 30 seconds and promptly after a name change (port description `TEST`), retains received neighbor identity/descriptions/PVID, and expires the snapshot according to the received TTL. Do not scrape UART logs as the app protocol.

LLDP is link-layer based and starts on link-up; it does not wait for DHCP/IP.

## Command behavior

For MVP, expose a “Run diagnostics” action that writes the seven UTF-8 bytes `netdiag` to Command. A successful ATT write response means the command was accepted/queued; completion arrives as a Report update. The call returns before the diagnostic pass finishes. A binary semaphore coalesces repeated triggers while a pass is already pending/running; repeated writes are not a queue.

No `lldp` command is registered; LLDP runs automatically with link state. The registered `ptp` command is outside the Flutter MVP.

The factory PIN is shared across devices. The app must prompt for a new PIN during setup; until the PIN changes, anyone who knows `123456` can attempt to pair with a nearby tester.

## Firmware update (OTA)

See [Flutter BLE firmware update handover](./flutter-ota-handover.md) for the app flow, wire format, recovery, and acceptance checks.

See [Compressed BLE OTA handover](./flutter-compressed-ota-handover.md) for the optional compressed transfer on supported testers.

## Relevant source

- [`connect.h`](../components/connect/include/connect.h): link events and DHCP detail API
- [`netdiag.h`](../components/netdiag/include/netdiag.h): report fields/status and netdiag API
- [`route_probe.h`](../components/netdiag/include/route_probe.h), [`route_probe.c`](../components/netdiag/route_probe.c): IPv4 ping, traceroute, MTR services and result states
- [`netdiag.c`](../components/netdiag/netdiag.c): pass order, partial-report behavior, and `netdiag` command registration
- [`captive_portal.c`](../components/netdiag/captive_portal.c): captive status logic
- [`lldp.h`](../components/lldp/include/lldp.h), [`lldp.c`](../components/lldp/lldp.c): LLDP snapshot and receive path
- [`ble_gatt.c`](../components/ble_gatt/ble_gatt.c): GATT service, JSON, security, and chunk framing
- [`diag_cmd.h`](../components/diag_cmd/include/diag_cmd.h): command registry interface and asynchronous trigger semantics
- [`diag_console.h`](../components/diag_console/include/diag_console.h): current UART transport
- [`app_main.c`](../main/app_main.c): components started on the device and current startup wiring
