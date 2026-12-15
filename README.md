# EtherGallop firmware

## Select a board and flash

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
