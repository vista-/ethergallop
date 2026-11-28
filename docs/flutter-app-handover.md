# Flutter app handover (MVP)

## Goal and scope

Build a Flutter app for connecting to an EtherGallop device over BLE, viewing its MVP connection/diagnostic state, and triggering the on-demand `netdiag` pass.

Keep the MVP to:

- Ethernet link and DHCPv4 lease state (`connect`)
- IP diagnostic report (`netdiag`)
- On-demand IPv4 ping, traceroute, and MTR probes (`route_probe`)
- LLDP neighbor information (`lldp`)
- A command trigger routed through the shared `diag_cmd` utility

Do not build screens or protocol support for PTP, RFC2544, or SFP DOM/DDM. Those are MVP++.

## Firmware BLE/GATT contract

The ESP32-S3 firmware advertises continuously as `EtherGallop`. It permits one connection and requires encrypted, authenticated persistent bonding for report reads and writes. The MVP passkey is `123456`; it is a bring-up convenience and **must be replaced before production**.

The custom 128-bit service UUID is `7B9E4D4E-1A6B-4E81-9A6D-454748000001`.

| Characteristic | UUID suffix | Properties |
|---|---:|---|
| Report | `000002` | Read, notify |
| Command | `000003` | Write |
| Report control | `000004` | Write |

The full characteristic UUIDs use the service UUID prefix with the final component replaced by the suffix above (for example, report: `7B9E4D4E-1A6B-4E81-9A6D-454748000002`).

### Report JSON

Small reports are returned directly by Report reads and notifications. The root envelope is:

```json
{
  "version": 1,
  "revision": 7,
  "data": {
    "linkUp": true,
    "ipv4Configured": true,
    "dhcp": null,
    "netdiag": null,
    "lldp": null,
    "routeProbe": null
  }
}
```

`data.dhcp`, `data.netdiag`, `data.lldp`, and `data.routeProbe` are `null` when unavailable. Link-down clears the DHCP, netdiag, and LLDP sections. All C fields are serialized explicitly; packed structs are not a wire format.

`version` is the wire-schema version; `revision` is an unsigned report revision represented as a JSON number. The `data` object has these fields:

- Link: `linkUp`, `ipv4Configured` (booleans).
- DHCP: `valid`, `ip`, `gateway`, `netmask`, `dnsMain`, `dnsBackup`, `leaseTimeS`, `renewTimeS`, `rebindTimeS`, `capportOptionPresent`, `capportOptionCaptive`, and `rawOptions`. Each raw option has `code`, `originalLength`, `truncated`, and lowercase hexadecimal `valueHex` (up to the captured 32 bytes).
- Netdiag: `uptimeS`, `captivePortal` (`unknown`, `notDetected`, or `detected`), `pingGateway`, `ping1111`, `pingGoogle`, `tcpGoogle80`, `stun`, `externalIp`, and `pmtud`. Ping objects contain `ran`, `sent`, `received`, `lossPct`, `rttMinMs`, `rttAvgMs`, `rttMaxMs`, and `jitterMs`. TCP fields are `ran`, `ok`, `port`, `connectMs`; STUN fields are `ran`, `sent`, `received`, `outOfOrder`, `lossPct`, `outOfOrderPct`, the three `rtt*Ms` values, and `jitterMs`; external-IP fields are `ran`, `ipv4Ok`, `ipv6Ok`, `ipv4`, `ipv6`; PMTUD fields are `ran`, `ok`, `pmtu`, `error`.
- LLDP: `ttlS`, `systemName`, `systemDescription`, `portDescription`, `pvidPresent`, and `pvid`.
- Route probe: `active`, `mode` (`ping`, `traceroute`, or `mtr`), `target`, `round`, `errorCode`, and `hops`. Each hop has `ttl`, `status`, `responder`, `rttMs`, and `errorCode`. Status is `echoReply`, `ttlExceeded`, `destinationUnreachable`, `icmpError`, `timeout`, `sendError`, or `resolveError`. Empty `responder` and `rttMs=0` mean no response was captured. `errorCode=0` means no error; nonzero values are the resolver's EAI code or a socket `errno`.

Numeric measurements are JSON numbers. Empty DHCP DNS and external-IP strings mean no address was captured. Check each diagnostic `ran` flag before interpreting its result.

`data.netdiag` contains uptime and captive-portal status; each ping has `ran`, sent/received counts, loss, RTT statistics, and jitter. It also contains TCP, STUN, external-IP, and PMTUD result fields. A captive-portal stop publishes the partial report. A `ran` value of `false` means the test was not performed.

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

- `connect_register_event_cb()` reports `LINK_UP`, `LINK_DOWN`, and `GOT_IP`; late subscribers get currently true state replayed.
- `connect_copy_report_state()` copies the link/IP state and DHCPv4 lease snapshot together.
- `netdiag_copy_report()` exposes a consistent copy of the last diagnostic pass, and `netdiag_register_report_cb()` signals publication (including a partial captive-portal report).
- `lldp_copy_neighbor()` and `lldp_register_neighbor_cb()` expose and signal the expiring LLDP snapshot.
- `diag_cmd_run("netdiag")` queues a manual netdiag pass and returns immediately.
- `route_probe_ping(host, ttl)`, `route_probe_traceroute(host)`, and `route_probe_mtr(host)` queue one probe, one trace, or continuous MTR. `route_probe_stop()` stops MTR.

### Ping, traceroute, and MTR

The secured Command characteristic accepts these exact ASCII writes. Negotiate an ATT MTU of at least 267 bytes to send the maximum 253-byte DNS name.

| Write | Behavior |
|---|---|
| `ping <host> <ttl>` | Send one IPv4 ICMP Echo probe with TTL 1–255 |
| `traceroute <host>` | Probe TTLs 1–128 sequentially; stop on Echo Reply or Destination Unreachable |
| `mtr <host>` | Start repeated 1-second probe rounds |
| `stop` | Stop an active MTR |

The existing seven-byte `netdiag` command remains supported. An ATT success means the request was queued, not completed. A second ping/trace/MTR request is rejected while one is active. Results arrive asynchronously in `data.routeProbe` through Report notifications and existing chunking.

Ping and traceroute resolve IPv4 addresses and IPv4 DNS names only. IPv6 is unsupported. Each probe waits up to one second. Traceroute can take up to 128 seconds when every hop times out; timeouts remain in `hops`. ICMP Time Exceeded replies are reported as `ttlExceeded`, not as Echo Reply or timeout.

MTR sends one probe per TTL in parallel, then publishes a new Report round every second. Its first round probes TTLs 1–128 to discover the terminal hop, but reports only hops through that terminal TTL. Later rounds probe only TTLs 1 through that hop. If the terminal response is missing in a round, the next round probes through TTL 128 again to rediscover a changed route. The first Echo Reply or Destination Unreachable marks the terminal hop. MTR stops when the client writes `stop` or BLE disconnects. Negotiate MTU 517 for fastest large-report transfer.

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

`netdiag_report_t` is packed and pointer-free in C, but it is **not yet a defined wire format**. It contains:

| Field | Contents |
|---|---|
| `uptime_s` | Device uptime when this pass began, in seconds |
| `captive_portal` | `UNKNOWN`, `NOT_DETECTED`, or `DETECTED` |
| `ping_gw`, `ping_1111`, `ping_google` | `ran`, sent/received counts, loss, min/average/max RTT, jitter |
| `tcp_google_80` | `ran`, `ok`, port, connect time |
| `stun` | `ran`, sent/received/out-of-order counts, loss, out-of-order percentage, RTT statistics |
| `ext_ip` | `ran`, IPv4/IPv6 success flags and textual address buffers |
| `pmtud` | Reserved result fields; the PMTUD call is currently disabled, so it stays not run |

Check each test’s `ran` flag before presenting its values. `ran=false` means the test was not performed, not that it failed. A detected captive portal stops the pass after the gateway ping; the published report is intentionally partial and later test fields remain not run. Unknown captive status does not stop the remaining checks.

The report getter returns the latest published snapshot. The BLE service notifies the new report after a pass completes, including a partial report stopped by captive-portal detection.

## LLDP status

`lldp_start()` sends an `EtherGallop` advertisement every 30 seconds (port description `TEST`), retains received neighbor identity/descriptions/PVID, and expires the snapshot according to the received TTL. Do not scrape UART logs as the app protocol.

LLDP is link-layer based and starts on link-up; it does not wait for DHCP/IP.

## Command behavior

For MVP, expose a “Run diagnostics” action that writes the seven UTF-8 bytes `netdiag` to Command. A successful ATT write response means the command was accepted/queued; completion arrives as a Report update. The call returns before the diagnostic pass finishes. A binary semaphore coalesces repeated triggers while a pass is already pending/running; repeated writes are not a queue.

No `lldp` command is registered; LLDP runs automatically with link state. Other registered commands/components such as `ptp`, `rfc2544`, and `sfp` are outside the Flutter MVP.

The firmware protocol is defined above. The static MVP passkey is not suitable for production and must be replaced with a per-device secure provisioning flow before release.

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
