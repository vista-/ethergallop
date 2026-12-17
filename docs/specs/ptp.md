# Precision Time Protocol observation

Both boards support IPv4 PTP and expose `run ptp`. Both S3 presets also support untagged IEEE 1588v2 over Ethernet without IP. Report estimates with validity flags. These readings do not establish clock synchronization accuracy.

## P4 observation window

Trigger once on first IPv4 acquisition and on each manual request. The application selects the EMAC hardware clock on P4. Start the managed `esp_ptp` client on `ETH_DEF`, poll every second for 15 seconds and stop the client. Retain the latest valid source ID, priority, path delay and latest successful local time sample. A successful detection sets `estimating`, GM and delay validity. Otherwise return `listening`. A nonzero local time marks time valid. Daemon start failure logs, publishes the initial report and returns. Manual rerun remains available.

## S3 continuous observation

Use software timestamps in the receiving task (`software/receive-task`). Derive local clock ID by inserting ff:fe in Ethernet MAC and toggling the universal/local bit. Port number is 1.

- At link-up open an independent `ETH_DEF` L2 TAP for EtherType `0x88f7` alongside LLDP. Accept untagged frames addressed to `01:1b:19:00:00:00` or the local MAC. Ignore our own transmissions and other destinations visible in promiscuous mode. Keep capture active on RX and TX. No VLAN decapsulation, peer-delay or 802.1AS timing.
- When IPv4 is ready also join `224.0.1.129` on UDP 319 and 320. Reopen UDP on address change. Discard UDP state on address loss or replacement. Preserve an active L2 exchange through IPv4 changes. Link loss resets both paths, including pending requests, candidates and anchors. Keep local identity and cumulative counters.
- Retry failed setup after one second while servicing the other transport. Manual trigger advances the next eligible delay request.
- Receive up to 256 bytes. Validate PTPv2, 34-byte minimum and declared length within received bytes. Use big-endian fields. Reject invalid timestamps (48-bit seconds, nanoseconds below one billion, total fits signed 64 bits). Nonzero transportSpecific produces `error` with `ESP_ERR_NOT_SUPPORTED` unless already observing the default transport. The first valid default-profile Sync or Announce selects one transport and domain. Ignore other transports and domains until reset or expiry, even for matching source and sequence numbers. A Sync arriving first starts the five-second Announce timeout.
- Announce (64 bytes minimum) establishes `masterObserved` unless already tracking Sync or estimating. Keep four candidates by domain and source port identity, expiring after 5 s. A full table replaces the oldest entry for a new source. Prefer lower priority1, class, accuracy, variance, priority2, GM identity, steps and source port identity in that order. This is an observed ranking. Keep GM distinct from sending master. Invalidate prior estimates when the selected source or GM changes.
- Sync (44 bytes minimum) records source, sequence and receive time, sets `syncSeen` on initial observation and can identify a master before Announce. Once Announce is valid, ignore Sync from any other source port or domain. One-step supplies origin directly. Two-step requires Follow_Up of matching domain, source and sequence with precise origin. Count messages independently of timing validity.
- For a matched pair younger than 5 s, send a 44-byte Delay_Req about once a second on the selected transport (UDP group port 319 or Ethernet multicast with local source MAC and two zero pad bytes to 60 bytes before FCS) with selected domain, local identity, incrementing sequence, control 1 and log interval 0x7f. Retain the associated Sync. Delay_Resp (54 bytes minimum) must match pending sequence, local requester and port, domain and source within 5 s.
- In ns let T1 be master Sync origin, T2 local Sync receipt, T3 local request send and T4 master request receipt. Reject T4 before T1. Delay is `((T2 − T3) + (T4 − T1)) / 2`. Accept [0, 1 s). Ignore correctionField. Anchor time T1 plus delay at T2, enter `estimating` and advance by local elapsed microseconds times 1000 on read. Offset is new anchor minus prior extrapolation. Offset and rate require at least 1 s between anchors and absolute offset below 1 s. Rate in ppb is integer `offset_ns × 1000000 / elapsed_us`.
- While detected, update age from the last received PTPv2 header roughly each second. More than 5 s without Sync invalidates timing and leaves master observation. More than 5 s without Announce clears detection, master, GM, candidate and domain selection and marks `stale`. Receive errors on the selected path publish `error` and numeric status. Recovery accepts new traffic. See [report](report.md) for wire types.

**S3 hardware check** — On each W5500 board, connect an untagged default-profile E2E master with DHCP disabled. Check BLE section 8 and capture for Sync, Announce, optional Follow_Up, Delay_Req and matching Delay_Resp. Verify LLDP continues. Acquire and lose IPv4 without disrupting L2. Stop the master, verify expiry, then acquire UDP. Unplug and replug to check old samples disappear.

**Acceptance** — P4 with and without a valid clock, repeat manually after the window. S3 replay one-step and two-step exchanges, unrelated response, domain change, candidate tie, source change, missing Announce, socket failure and replug. With T1=1000, T2=5000, T3=7000 and T4=3400 ns expect 200 ns delay, anchor 1200 ns and no first-sample rate.

Use signed 64-bit nanoseconds in [Report v3](report.md). Presence distinguishes a valid zero estimate from an absent one. Clock IDs are eight bytes in observed order.

Evidence — `components/ptp_probe/{CMakeLists.txt,ptp_probe.c,ptp_probe_s3.c}` and `main/app_main.c`.
