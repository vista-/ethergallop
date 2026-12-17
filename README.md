# EtherGallop firmware

## Select a board and flash

Activate ESP-IDF **v6.1.1** to match the [release builds](docs/specs/releases.md). Earlier SDKs lack required security fixes. When switching SDK versions, start with a clean build directory for each preset.

Select the board preset when building. Each preset has its own build directory and generated `sdkconfig`, so switching boards does not change another board's configuration:

```sh
idf.py --preset default build              # EtherGallop v0.67-YB (ESP32-S3)
idf.py --preset dev-ws-s3-eth build        # older ESP32-S3 pinout
idf.py --preset dev-ws-p4-eth build        # ESP32-P4
idf.py --preset default -p PORT flash monitor
```

`default` and `v0.67-YB` select the same board and build directory. Use the same preset for build, flash, monitor, and menuconfig. Check the physical board revision before flashing. The old root `sdkconfig` remains as a legacy snapshot; presets use the files under `build/`. S3 and P4 have separate dependency lock files.

In the ESP-IDF VS Code extension, run **ESP-IDF: Select Project Configuration**, choose the matching preset, then build or flash. The extension remembers the selection for this workspace. Remove any old `idf.customExtraVars.IDF_TARGET` workspace override; the preset now chooses the target.

S3 presets use USB Serial/JTAG as the primary console. If reusing an existing generated `sdkconfig` from another checkout, select **USB Serial/JTAG Controller** as the primary console in menuconfig; defaults only apply when that config is first created.

To roll back to the old workflow, build without a preset after removing or renaming `CMakePresets.json`; the root `sdkconfig` is unchanged.

The S3 flash layout has two 2 MiB OTA slots. See the [partition migration guide](docs/esp32s3-ota-partition-migration.md) before upgrading a device that has the old single-app layout.

## W5500 SPI clock

Each S3 board preset has its own W5500 SPI clock setting under **EtherGallop board** in menuconfig. Both v0.67-YB and dev-WS-S3-ETH default to 33 MHz.

## Companion protocol and firmware tests

S3 firmware on this branch requires a matching Report v3 app. Generate the app's protobuf bindings from [report.proto](protocol/report.proto) and test them against the [shared frames](docs/refactor/fixtures/report-v3.json). The [BLE handover](docs/refactor/handover.md) covers discovery, partial results and recovery. Command, capture and OTA formats stay unchanged.

The [refactor plan and specifications](docs/refactor/plan.md) describe ownership and behavior. See [verification](docs/refactor/verification.md) for host tests, binding regeneration and release checks. The firmware build includes the nanopb encoder and generated C bindings. It needs no separate protobuf installation.
