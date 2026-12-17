# LLDP discovery and advertisement

On either board, bind a layer-2 tap to `ETH_DEF` for EtherType `0x88cc`. Enable all-multicast and promiscuous reception. This affects what [capture](capture.md) can see. Begin on link up without waiting for IP. Pause on loss, clear the neighbor and resume on reconnect.

## Transmit

Send on first activation, then every 30 seconds. A local name change wakes the active sender. Use destination `01:80:c2:00:00:0e`, local Ethernet source, network byte order, 7-bit type and 9-bit length. Emit these TLVs in order.

1. Chassis ID, subtype 4 plus six MAC bytes.
2. Port ID, subtype 7 plus ASCII `1`.
3. TTL, two bytes representing 120 seconds.
4. Port description `TEST`.
5. System name, up to 31 bytes. Default `EtherGallop` until set by [identity](ble.md).
6. End, zero length. Pad the Ethernet frame to at least 60 bytes before FCS.

Log failed writes and continue the schedule.

## Receive

Read up to 512 bytes, skip the 14-byte Ethernet header. Walk bounded TLVs until End or the reader stops. Require nonempty chassis and port TLVs and a two-byte TTL. A qualifying positive TTL replaces the single neighbor and its monotonic deadline. TTL zero clears the slot regardless of sender. Check expiry once per second. No multi-neighbor table or chassis matching.

Store system name, system description and port description, truncated to 63, 127 and 63 bytes respectively. IEEE 802.1 OUI `00:80:c2` subtype 1 supplies the big-endian PVID. Ignore unknown fields. Missing optional fields reset on replacement. Never read beyond supplied bytes. The current reader can retain complete mandatory fields before a truncated tail.

For IEEE 802.1 subtype 3 (VLAN Name), read the two-byte big-endian VLAN ID, one-byte name length and exactly 1–32 name bytes. Prefer a name matching the PVID regardless of TLV order. Otherwise use the first valid name. Leave the name empty if the current advertisement has no valid VLAN Name TLV, even when it supplies a PVID. Preserve the raw bytes in [Report v3](report.md#lldp-vlan-name).

Notify on publication and on clearing a valid neighbor. Replay an existing valid slot to a late observer. The baseline S3 v2 `lldp` object contains numeric `ttlS` (advertised value), `pvid`, boolean `pvidPresent` and strings `systemName`, `systemDescription`, `portDescription`. See [report](report.md) for absence.

**Acceptance** — Decode a sent frame before DHCP and after rename. Feed missing mandatory fields, truncated TLVs, PVID zero vs absent, oversized text and two senders. Test multiple VLAN names before the PVID, a 32-byte name without a PVID, a bad length and a replacement without a name. A refresh extends expiry. TTL zero, expiry and cable pull each remove a valid result. Reconnect restores both directions.

Report v3 carries retained neighbor text as bytes. Preserve the existing bounded observation and let the client replace invalid UTF-8 during display. Absent PVID differs from VLAN zero.

Evidence — `components/lldp` and `components/net_headers/include/lldp_proto.h`. The TLV codec lives in `components/lldp/lldp_tlv.c`.
