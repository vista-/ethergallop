# EtherGallop firmware

EtherGallop is an ESP32-S3 (and ESP32-P4)-based network tester, focusing on wired network testing. The results of the tests are streamed via Bluetooth Low Energy (BLE) and can be viewed through the EtherGallop companion app, available for both iOS and Android.

The current firmware has the following diagnostic capabilities:
- **IPv4 and IPv6 support** (latter is SLAAC only, due to LwIP limitations)
- **Automatic on-link diagnostic reports**, which include:
  - Pinging gateway and configured targets, both for IPv4 and IPv6
  - DNS resolution testing
  - TCP :80 connectivity testing
  - Path loss and out-of-order delivery testing using UDP STUN probes
  - Captive portal detection
  - External IP address detection
  - Path MTU detection (both for IPv4 and IPv6)
- **LLDP support**, RX and TX, including limited LLDP decode support for well-known TLVs (system name, description, vlan ID/name)
- **On-demand ping and MTR** support
- **Packet captures** up to 384 bytes packet size with truncation support
- **IEEE 1588 (PTP) follower support**, both L2 and L3.

The tester can be used via BLE (preferred) or USB UART. The USB UART interface is limited compared to the BLE characteristics and services available, and is only used for debugging. 

## Build and flashing instructions

Activate ESP-IDF **v6.1.1** to match the [release builds](docs/specs/releases.md). When switching SDK versions, start with a clean build directory for each preset.

Select the board preset when building. Each preset has its own build directory and generated `sdkconfig`, so switching boards does not change another board's configuration:

```sh
idf.py --preset default build              # EtherGallop v0.67-YB (YelloByte ESP32-S3-ETH)
idf.py --preset dev-ws-s3-eth build        # ESP32-S3 devkit (WaveShare ESP32-S3-ETH)
idf.py --preset dev-ws-p4-eth build        # ESP32-P4
idf.py --preset default -p PORT flash monitor
```

`default` and `v0.67-YB` select the same board and build directory. Use the same preset for build, flash, monitor, and menuconfig. Check the physical board revision before flashing. The old root `sdkconfig` remains as a legacy snapshot; presets use the files under `build/`. S3 and P4 have separate dependency lock files.

In the ESP-IDF VS Code extension, run **ESP-IDF: Select Project Configuration**, choose the matching preset, then build or flash. The extension remembers the selection for this workspace. Remove any old `idf.customExtraVars.IDF_TARGET` workspace override; the preset now chooses the target configuration.

S3 presets use USB Serial/JTAG as the primary console. If reusing an existing generated `sdkconfig` from another checkout, select **USB Serial/JTAG Controller** as the primary console in menuconfig; defaults only apply when that config is first created.

To roll back to the old workflow, build without a preset after removing or renaming `CMakePresets.json`; the root `sdkconfig` is unchanged.

The S3 flash layout has two 2 MiB OTA slots.

## W5500 SPI clock

Each S3 board preset has its own W5500 SPI clock setting under **EtherGallop board** in menuconfig. Both v0.67-YB and dev-WS-S3-ETH default to 33 MHz.

## Companion protocol and firmware tests

S3 firmware on this branch requires a matching Report v3 app. Generate the app's protobuf bindings from [report.proto](protocol/report.proto) and test them against the [shared frames](docs/refactor/fixtures/report-v3.json). The [BLE handover](docs/refactor/handover.md) covers discovery, partial results and recovery. Command, capture and OTA formats stay unchanged.

The [refactor plan and specifications](docs/refactor/plan.md) describe ownership and behavior. See [verification](docs/refactor/verification.md) for host tests, binding regeneration and release checks. The firmware build includes the nanopb encoder and generated C bindings. It needs no separate protobuf installation.
