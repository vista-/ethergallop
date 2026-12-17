# Report v3 over BLE

The [proto3 schema](../../protocol/report.proto) defines field numbers and types. The [handover](../refactor/handover.md) defines GATT discovery, framing, mapping, refresh, reassembly and recovery. The [shared fixtures](../refactor/fixtures/report-v3.json) cover interoperability. Only the historical sections below describe v2.

## Encoding and evolution

- Encode one `eg.Section` per revision with nanopb. Use one payload choice matching the header ID or an explicit clear for withdrawn data. Empty and invalid messages never represent a successful measurement. The test state determines whether scalar measurements apply. A completed zero is meaningful even when proto3 omits its default wire value.
- Use the bounds in [report.options](../../protocol/report.options) for firmware storage. Enforce at most 64 hops, 16 options and 32 stored bytes per option. Use bytes for raw observations that can contain NULs or malformed text. Textual IP addresses and the validated device name remain strings. Keep local clock values as integers and preserve presence for measurements where zero is valid.
- Use length-aware buffers. Compare the full encoded bytes only within the same firmware version. Reject oversized or failed encoding without replacing the cache or advancing its revision. Never allocate one maximum report per section. Network callbacks only publish state.
- Reserve retired tags and enum numbers. Additive fields must be safe to ignore. Coordinate incompatible semantic or framing changes with a new version and matching client. Preserve the existing command, capture and OTA contracts.

## PTP observation context

Section 8 sets exactly one context ID. Ethernet PTP uses `Ptp.link_id` (field 25) matching the current nonzero connection link ID, including before DHCP. IPv4 PTP keeps the existing `address_id`. While listening without a selected transport, use the IPv4 ID when available and the link ID otherwise. Clear the section when its context expires. Keep link-scoped measurements across address changes. Older readers that require an IPv4 ID need updated bindings and context checks to display L2. See [PTP](ptp.md) for transport selection.

## Ethernet MAC

Report v3 section 2 (Identity) includes `ethernet_mac` (field 7) alongside device name, board version and firmware version. Send the six raw octets in address order, including leading zeroes. Both S3 boards configure the Ethernet interface with `esp_read_mac(..., ESP_MAC_ETH)`. Use that same source for Identity, independent of the tester name, cable state and IP configuration. If the read fails, fail encoding and preserve the previous revision.

The [companion](companion.md#what-the-user-should-see) formats these bytes as lowercase hexadecimal pairs separated by colons. For example, `02 00 0A BC DE FF` displays as `02:00:0a:bc:de:ff`. An empty field indicates older firmware. Reject any other length except six and refresh section 2.

## LLDP VLAN name

Section 6 carries the [advertised VLAN name](lldp.md#receive) in `Neighbor.vlan_name` (field 7, bytes, up to 32). Decode observed text with replacement for malformed UTF-8. Missing names decode as empty bytes on new and legacy reports. A missing name leaves the rest of the neighbor intact. Withdrawal still clears the entire section.

## Diagnostic target fields

Distinguish [saved settings](ble.md#diagnostic-target-settings) from the [targets used by a pass](diagnostics.md#target-selection). The strings below are defined in `protocol/report.proto` and bounded in `protocol/report.options`.

| Section | Fields and tags | When to send |
| --- | --- | --- |
| Identity | `ping_ipv4` (4), `ping_ipv6` (5), `dns_tcp_host` (6) | Effective settings including defaults, even before a run. Refresh after a successful write. |
| Family | `ping_target` (13), `dns_tcp_host` (14) | The pass snapshot from pending through complete. Omit when no run applies. |

Allow 15 bytes for IPv4, 45 for IPv6 or either family, and 253 for the hostname, plus string terminators in firmware. Keep the measurement slots `ping1111` (6), `ping_google` (7) and `tcp_google80` (8) for direct ping, hostname ping and TCP respectively. Keep v3 framing unchanged.

Regenerate nanopb with `protocol/generate.sh`. Update `components/ble_gatt/report_encode.c`, the shared v3 fixtures and decoder tests. Verify maximum-length values, old payloads without these fields and a saved target differing from the last run.

## Required progressive delivery

Follow the [companion acceptance criteria](companion.md). Each published section includes all available results for its current context. A `pending` family can contain finalized measurements. A partial traceroute carries completed hops with `active=true`. Render a section only after receiving and validating all its bytes.

1. Publish on meaningful change. Secure connection readiness, carrier, address changes, invalidation, completed measurements and terminal states must not wait for the three-second fallback. Support refresh during a pass. Never make a producer wait for the phone.
2. Coalesce bursts into the latest consistent state. Do not send one revision per ping reply, STUN packet or timer tick. Retain the need to refresh if the queue fills or notification submission fails. Retry when capacity returns without spinning. Explicit refresh must work even when data is unchanged.
3. Allow the client to finish a coherent revision of each section under sustained ordinary updates. Coalesce newer observations during transfer and make the latest snapshot available promptly afterward. Bound the wait for an abandoned transfer. The current published revision remains authoritative until replaced. Reject stale data and invalid requests. No mixing bytes, extending a download indefinitely or retaining an unbounded history.
4. Supersede obsolete network state on address or link loss even mid-transfer. Discard displaced data and refresh from current state. Clear transfer state on disconnect, loss of authorization or relevant MTU change. Never deliver queued frames to a replacement connection.
5. Under PTP, MTR or capture load, ensure both request responses and fresh results make progress. Check completion on the phone, including reassembly and rendering. Log missed updates and distinguish transport delay from test duration.

## Historical v2 transport at b1d6014

S3 [BLE](ble.md) Report carries a compact UTF-8 JSON snapshot. No trailing NUL on the wire. Root keys are numeric `version` (2), numeric `revision` and object `data`. Start revision at 1. Compare serialized data bytes, increment on change and skip zero on unsigned 32-bit wrap. A repeated notification can carry the same revision. Each serialized data and envelope buffer is currently 24576 bytes including space for termination. Encoding or allocation failure is an error. Never present a partial JSON document as a successful revision.

The baseline serializes snapshots on connectivity, diagnostic, LLDP, route and PTP updates. PTP state changes bypass its one-second coalescing interval. A three-second idle queue timeout forces refresh. Notify subscribers on change and on explicit refresh, diagnostic or route events even if unchanged. Events can coalesce. A read returns the current cache. The event queue holds 16 items and producers do not block on a full queue. Treat individual sources as independently updated.

## Baseline v2 data schema

Keys are case sensitive. Preserve nulls, empty strings, zeros and false flags as distinct values. All keys listed for an object are present when that object is present. Unless marked otherwise, measurement values and counters are JSON numbers.

| `data` member | Type and availability |
| --- | --- |
| `deviceName`, `boardVersion`, `firmwareVersion` | Strings from [identity](ble.md) and [build](boards.md) |
| `connection` | Always present, described below |
| `netdiag` | [Diagnostics](diagnostics.md) object only with link and a published report, otherwise null |
| `lldp` | [Neighbor object](lldp.md) only with link and a valid neighbor, otherwise null |
| `routeProbe` | [Route object](routes.md) when a request exists, otherwise null. Independent of link. |
| `ptp` | [PTP](ptp.md) object on successful snapshot, otherwise null |

### Connection

- `linkUp` boolean and `ipv4` and `ipv6` objects.
- `ipv4.configured` boolean requires link and IPv4 availability. `ipv4.dhcp` also requires a valid DHCP snapshot and is null otherwise. DHCP holds booleans `valid`, `capportOptionPresent`, `capportOptionCaptive`, strings `ip`, `gateway`, `netmask`, `dnsMain`, `dnsBackup`, numeric `leaseTimeS`, `renewTimeS`, `rebindTimeS` and array `rawOptions`. Each option has numeric `code`, `originalLength`, boolean `truncated` and lowercase separator-free string `valueHex`. See [limits](connectivity.md).
- `ipv6` has booleans `configured`, `raSeen`, `raManaged`, `raOther`, `dhcp6Enabled`, strings `address`, `linkLocalAddress`, `router`, `dnsMain`, `dnsBackup` and numeric `routerLifetimeS`. Configured requires link and a global address. Numeric `prefixLength` and `linkLocalPrefixLength` are 64 with link and the corresponding address, otherwise null. Missing addresses are empty.

### Netdiag

`uptimeS` and two objects `ipv4` and `ipv6`. Each contains string `state` (`pending`, `complete` or `notApplicable`) and these objects even when skipped.

| Keys | Fields |
| --- | --- |
| `pingGateway`, `ping1111`, `pingGoogle` | Boolean `ran`, numbers `sent`, `received`, `lossPct`, `rttMinMs`, `rttAvgMs`, `rttMaxMs`, `jitterMs` |
| `tcpGoogle80` | Booleans `ran`, `ok`, numbers `port`, `connectMs` |
| `externalIp` | Booleans `ran`, `ok` and string `address` |
| `pmtud` | Booleans `ran`, `ok`, numbers `pmtu`, `error` |

IPv4 also has string `captivePortal` (`unknown`, `detected` or `notDetected`) and `stun` with all ping fields plus `outOfOrder` and `outOfOrderPct`.

### PTP

- Strings `state` ([values](ptp.md)), `timestampMode`, `localId` and `profile` (`default` for transportSpecific zero, otherwise `unsupported`). `masterId` and `gmId` are strings or null according to validity. IDs encode eight bytes as 16 lowercase hex digits.
- Booleans `detected`, `sampleValid`, `offsetValid`, `delayValid`, `rateValid`, `ptpTimeValid`, `masterValid`, `gmValid`, `observedBest` and `announceValid`.
- Numbers `statusCode`, `domain`, `transportSpecific`, `masterPortNumber`, `lastRxAgeMs`, `syncCount`, `followUpCount`, `delayReqCount`, `delayRespCount` and `announceCount`. Respect validity flags even when a value is numeric.
- `offsetNs`, `pathDelayNs` and `ratePpb` are numbers when valid, otherwise null. `localPtpTimeNs` is a decimal **string** or null. `announce` is null unless valid. Its fields are numeric `priority1`, `clockClass`, `clockAccuracy`, `offsetScaledLogVariance`, `priority2`, `stepsRemoved`, `utcOffset` and boolean `timeTraceable`, `frequencyTraceable`, `ptpTimescale`.

## Byte transport

1. Read 02 directly if JSON fits MTU minus 1. Notifications carry JSON directly if it fits MTU minus 3. Otherwise send a 12-byte descriptor. Binary layout in order is revision u32, index u16, count u16 and total JSON bytes u32. Descriptor index is 65535. Count is ceiling of total divided by (MTU minus 15).
2. Subscribe to 02. Write exactly six bytes to 04 containing revision u32 and zero-based index u16. ATT acceptance queues a response. Bad length or a full queue fails the write. A request requires a live secure subscribed connection at response time.
3. Receive the same header with requested index followed by the corresponding slice. A stale revision or invalid index yields a header alone with **current** revision, requested index, count 0 and current total. Restart from a fresh read on rejection, timeout, MTU change or inconsistent metadata.
4. Concatenate by index. Require matching revision, count and total, verify length, then decode UTF-8 and check envelope revision. Individual slices can split code points.

**Baseline v2 checks** — With MTU 23 and 25 bytes of test input, expect lengths 8, 8, 8, 1. Test direct-read boundary separately. Check MTU 517, duplicate requests, stale rejection, rapid PTP updates, maximum DHCP, 64 hops, LLDP expiry, null transitions, wrap, malformed writes and disconnect between request and notification. Run the [phone timing and starvation tests](companion.md) with a deliberately stalled measurement and a busy report source.

The live v3 encoder and transport are in `components/ble_gatt/{report_encode,report_frame,ble_gatt}.c`. Baseline evidence at `b1d6014` — `components/ble_gatt/ble_gatt.c` functions `serialize_report`, `report_access`, `control_access`, `send_report_chunk` and `report_task`.
