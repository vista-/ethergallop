# Board selection, firmware identity and boot

Use one Ethernet interface with key `ETH_DEF`. Each build selects exactly one board. Reject unsupported targets. The application requires ESP-IDF 6.1.1 or later for security fixes. Both target locks and the [release workflow](releases.md) use 6.1.1.

On S3, ESP-IDF 6.1.1 registers five private include paths under the wrong component in `esp_wifi` and `wpa_supplicant`. The version-specific correction in `main/CMakeLists.txt` keeps those paths on their compiler targets while removing the duplicate ownership claims. Component validation stays enabled. Recheck both S3 presets and remove the correction when upgrading to an SDK with the upstream fix.

| Preset | Reported board | Build directory under `build/` | Ethernet | Console |
| --- | --- | --- | --- | --- |
| `default` or `v0.67-YB` | v0.67-YB | v067-yb | S3 W5500 | USB Serial/JTAG |
| `dev-ws-s3-eth` | dev-WS-S3-ETH | dev-ws-s3-eth | S3 W5500 | USB Serial/JTAG |
| `dev-ws-p4-eth` | dev-WS-P4-ETH | dev-ws-p4-eth | P4 EMAC + IP101 | UART |

Both S3 presets include BLE, capture and [OTA](ota.md). P4 runs wired diagnostics, LLDP, PTP and console without those S3 services. All use preset-local generated `sdkconfig` and target-specific dependency locks. Layer shared defaults, then S3 defaults and revision defaults for S3. Root snapshots do not configure these presets. Preserve Kconfig names and migration aliases.

## Electrical interface

- S3 uses SPI2 mode 0, DMA auto, queue depth 20, RX stack 4096 bytes, Ethernet MAC from `ESP_MAC_ETH` and GPIO ISR service. Clock default 33 MHz for each revision, independently selectable 1–80 MHz. The configuration range does not certify reliable operation at every frequency.
- In MOSI, MISO, SCLK, CS, INT, RESET order use GPIOs `11,13,12,14,18,21` for v0.67-YB and `11,12,13,14,10,9` for dev-WS-S3-ETH. The profile declares UART1 TX/RX 4/5 on v0.67-YB and -1/-1 on the development board. Neither is the S3 console.
- P4 uses external RMII reference clock input 50, MDC 31, MDIO 52, PHY address 1 and reset 51.

## Startup contract

1. Print the firmware version. Use the exact Git tag on HEAD, otherwise `v0.0.0-` plus `git rev-parse --short=7 HEAD`. Fail generation without a revision. Regenerate on incremental builds. BLE reports the same value. Inspect S3 OTA state before peripheral setup.
2. Initialize the TCP/IP stack and default event loop once, create the default Ethernet netif, install the selected driver and attach glue. On S3, install passive capture after attach and before starting traffic.
3. Start [connectivity](connectivity.md) with listeners ready before starting Ethernet. Downstream subscribers can join after link or address acquisition. Do not block boot on cable, DHCP or internet access.
4. Register the shared Ethernet L2 TAP once and enable all-multicast and promiscuous reception for LLDP and S3 PTP. Start LLDP here on P4. Start PTP, automatic diagnostics and route probing in that order on both. On S3, diagnostics initializes NVS and loads [test targets](diagnostics.md#target-selection) before starting its workers. Start BLE after its report sources exist, load identity before the first LLDP transmission, then start LLDP.
5. Start the [console](console.md). Complete S3 OTA verification or baseline initialization as specified in [OTA](ota.md).

Checked startup failures are fatal. Pending verification adds rollback handling. **Baseline gap** — `app_main` ignores the PTP start result and some initializers abort internally. Characterize those paths before changing which failures block boot.

## Acceptance

Build each distinct preset cleanly and switch back without copying configuration. Compare target, GPIOs, interface, partitions, version and command list. On each matching board boot with cable absent and already connected. Verify prompt availability, lease acquisition on plug, first LLDP name and recovery after unplug. Compare a tagged build and an untagged incremental build.

Evidence — `CMakePresets.json`, `cmake/firmware_version.cmake`, `sdkconfig.defaults*`, `components/board_profile`, `main/CMakeLists.txt`, `main/board_eth_init_esp32*.c`, `main/app_main.c`.
