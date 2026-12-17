# BLE discovery, pairing, identity and commands

The table lists the v3 GATT database. Suffixes 02 and 04 are retired in the [coordinated cutover](../refactor/handover.md). No cross-version support is required. Preserve the remaining services and security rules.

S3 only. One NimBLE peripheral connection, preferred ATT MTU 517, persistent bonds. UUIDs below use the prefix `7B9E4D4E-1A6B-4E81-9A6D-4547480000` followed by the two hexadecimal digits shown. Multibyte header fields are little-endian. Section contents use proto3 wire encoding.

| Suffix | Function | Operations |
| --- | --- | --- |
| 01 | Diagnostics primary service | Advertised |
| 0C | [Report v3](report.md) | Notify only |
| 03 | Command | Write with response |
| 0D | Refresh v3 | Write with response |
| 05 | [Capture status](capture.md) | Read |
| 06 | Capture stream | Notify |
| 07 | [OTA primary service](ota.md) | Discover after connection |
| 08 | OTA control | Write with response |
| 09 | OTA raw data | Write with response |
| 0A | OTA status | Read, notify |
| 0B | OTA compressed data | Read, write without response |

## Session

Initialize NVS without erasing it on error. Register GAP, GATT and both custom services. At host sync verify Report v3, Refresh and both capture handles against registration. If missing or mismatched, do not advertise. Send Service Changed over the full handle range for subscribed bonded clients. Advertise general discoverability, BLE only, GAP appearance 0x0500 and complete service 01 UUID. Put name in scan response, shortened to at most 29 bytes on UTF-8 boundaries and marked shortened if needed. Successful advertising start signals [OTA readiness](ota.md).

Configure display-only passkey, bonding, MITM, Secure Connections and encryption and identity key distribution. Initiate security on connect and use the stored passkey for display requests. Delete the peer record and retry on repeat pairing. Permit protected values and outgoing data only with a live encrypted, authenticated, bonded connection. Recheck at send time. Subscription alone grants no access. Preserve early encryption or subscription events around connect and ignore stale handles. Reauthenticate on reconnection. Missing peer key on the current connection deletes the peer bond and terminates the connection. Failed security must never expose reports, frames or firmware state.

Track report, capture and OTA subscriptions separately. Refresh after security, Report subscription and on demand. MTU events update capture readiness. On disconnect clear session flags, invalidate capture work, notify OTA of loss, stop active MTR and resume advertising. Host reset clears connection and capture state and informs OTA. Recheck handles at next sync.

## First usable report

After security and subscription, support immediate synchronization of [current results](report.md) including in-progress measurements. In v2 the client can read the snapshot. In the v3 client flow, subscribe and request all sections on each reconnect. Handle either ordering of security and subscription. Keep command handling and report refresh responsive while diagnostics, PTP, routes or capture are busy. Protect OTA and capture session boundaries. No settings, subscription or security relaxation is needed for faster feedback.

## Identity

Include the [Ethernet MAC](report.md#ethernet-mac) in the protected section 2 report. A `get_identity` request returns it with the board and firmware versions, including after a rename. No additional characteristic or command is required.

Persist `name` (string) and `pin` (u32) in namespace `ble_identity`. Missing, too-long or invalid stored name falls back to `EtherGallop-xxxxxx` with lowercase hex of the last three Ethernet MAC bytes, then commit. Missing PIN defaults to `123456`. Accept stored values 0–999999. Larger values fail startup. Preserve leading zeros when presenting six digits. Do not expose PIN through report or logs. Propagate startup storage errors.

Names contain 1–31 UTF-8 bytes. Reject ASCII controls below 0x20, DEL, U+0080–U+009F, bad continuation, overlong encodings, surrogates, out-of-range code points and incomplete sequences. Spaces are data. A PIN is exactly six ASCII digits.

| Command | Effect |
| --- | --- |
| `get_identity` | Request asynchronous report refresh |
| `set_name NAME` | Set GAP name and persist name. Restore previous GAP name on storage failure. Retain bonds. |
| `set_pin PIN` | Persist PIN and clear bonds. Attempt to restore old PIN on bond-clear failure. |
| `set_name_pin NAME PIN` | Split at the last ASCII space. Validate both, commit both, apply GAP name and clear bonds. On failure attempt restoration of both persisted values and GAP name. Log incomplete rollback. |
| `link_set 0`, `link_set 1`, `dhcp_flush` | [Administrative controls](connectivity.md) |
| `netdiag` | Queue [diagnostics](diagnostics.md) |
| `capture_start`, `capture_stop` | [Capture session](capture.md) |
| `ping HOST TTL`, `traceroute HOST`, `mtr HOST`, `stop` | [Route probes](routes.md) |

On successful identity mutation update live values, propagate changed names to LLDP, then disconnect after about 250 ms (immediately if queueing fails). Report refresh is asynchronous. A changed PIN requires new pairing. No BLE `ptp` or arbitrary console command.

Command writes are 1–264 bytes, exact case, no NUL or line terminator. Return ATT invalid attribute value length for invalid size, value not allowed for malformed/unknown commands or invalid arguments, insufficient resources for invalid operation state (except idle or inapplicable stop, which returns value not allowed) and unlikely error for storage/internal failures. ATT success means accepted. Check each feature's result separately.

**Acceptance** — Discover both services and test every operation before pairing, during reauthentication and after bonding. Test Unicode at 29 and 31 bytes, PIN `000001`, invalid separators, persistence across restart, storage and bond failures, repeat pairing, restored subscriptions, stale callbacks and advertising recovery. Verify persisted name on first LLDP transmission. Run [companion timing checks](companion.md), including late subscription during a pass.

## Diagnostic target settings

On both S3 boards, use Command (03), write with response, on an encrypted, authenticated, bonded connection. Each command changes one [diagnostic target](diagnostics.md#target-selection). Use one ASCII space before the value.

| Setting | Command | Default |
| --- | --- | --- |
| IPv4 ping | `set_ping4 ADDRESS` | `1.1.1.1` |
| IPv6 ping | `set_ping6 ADDRESS` | `2606:4700:4700::1111` |
| DNS/TCP :80 test target | `set_dns80 HOST` | `google.com` |

- Require a bare unicast IP literal of the matching family. Reject unspecified addresses, IPv4 limited broadcast, IPv4-mapped IPv6, brackets and zone suffixes. Exclude IPv6 link-local addresses because the direct ping has no interface scope. Allow private IPv4 and unique local IPv6 destinations.
- Require a DNS hostname of 1–253 ASCII bytes. Each dot-separated label has 1–63 letters, digits or hyphens and starts and ends with a letter or digit. Reject IP literals, URLs, ports, empty labels and whitespace. Validate syntax locally. DNS availability is measured during the pass.
- Apply the existing Command length and ATT error rules. The longest hostname command is 263 bytes. Send one complete command per write. Never truncate a value or split it across independent commands.
- Commit the validated string in the `netdiag` NVS namespace under `ping4`, `ping6` or `dns80` before publishing it. On failure keep the previous live value and return an error. On success refresh [Identity](report.md#diagnostic-target-fields). Keep the connection and bonds. Writing the listed default restores that setting. No automatic rerun. A 253-byte hostname needs an ATT MTU of at least 266 for a single write.

Evidence — `components/ble_gatt/ble_gatt.c`, `components/ble_ota/ble_ota.c` and `sdkconfig.defaults.esp32s3`.
