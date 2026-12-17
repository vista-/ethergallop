# Refactor checks

Run from the repository root with ESP-IDF 6.1.1 activated. The generated nanopb C bindings and encoder are included. Building a board does not require the generator.

```sh
idf.py --preset default build
idf.py --preset dev-ws-s3-eth build
idf.py --preset dev-ws-p4-eth build
idf.py --preset v0.67-YB build
```

The two v0.67 names select one board. Use a fresh checkout for the release matrix. For existing generated configurations verify that `CONFIG_LWIP_MAX_SOCKETS` is at least 12. Concurrent probes share the socket pool with RA, PTP and route work.

## Regenerate and test

Use protoc 37.0, Python protobuf 7.37.0 and nanopb 0.4.9.3. Keep generator dependencies separate from ESP-IDF's environment. Host checks also use a C11 compiler and zlib development files.

```sh
python3 -m venv build/proto-env
. build/proto-env/bin/activate
python -m pip install nanopb==0.4.9.3 protobuf==7.37.0
sh protocol/generate.sh
git diff --exit-code -- components/ble_gatt/generated
sh tests/run.sh
```

Use [the schema](../../protocol/report.proto) and [fixture](fixtures/report-v3.json) together. The host checks exercise the production C encoder and framing, independently decode sections, and simulate callback order and BLE pressure. The OTA host adapter exercises block accounting with zlib. It cannot certify ROM miniz, flash or rollback.

After an intentional schema or example change, review the fixture diff from `python3 tests/test_report.py --update-fixtures`. Ordinary test runs compare against the checked-in bytes. Coordinate any breaking change with the app.

## Results at a7956da

Built the three profiles and switched back through the alias in an isolated checkout with ESP-IDF 6.1. Generated configuration and build directories started clean. Rebuilt all presets after the final route changes. Dependency locks stayed unchanged during verification. The linker maps resolve the DHCP hook to `connect.c` on all profiles and include the report encoder only on S3. Neither target links cJSON. IDF emitted component validation warnings involving its own `wpa_supplicant` and `esp_wifi` dependencies.

| Preset | App binary bytes | App partition free | DIRAM used, bytes | BSS, bytes |
| --- | ---: | ---: | ---: | ---: |
| `default` and `v0.67-YB` | 0xfb190 | 51% | 153400 | 50912 |
| `dev-ws-s3-eth` | 0xfb190 | 51% | 153400 | 50912 |
| `dev-ws-p4-eth` | 0xd9c40 | 15% | 119202 | 28736 |

The baseline S3 binaries built directly through CMake were 0xfcf30 and 0xfcf40 bytes respectively. Baseline P4 attempted to compile S3 BLE code. The revised presets avoid literal `${sourceDir}` paths with IDF 6.1. S3 still has two 2 MiB slots and rollback enabled. P4 uses its existing single-app layout.

The host suite passed. Regenerating the C bindings yielded no diff. The pinned nanopb encoder, headers and license matched upstream byte for byte. Tests cover partial results during a pending pass, ping lifetimes, DHCP option 114, lease loss, protocol parsing, MTR cancellation, stale route contexts, simulated notification pressure and authentication loss, capture reassembly at both MTU extremes and compressed OTA block accounting.

The initial partial IPv4 fixture encoded to **54 bytes** including its protobuf wrapper. The earlier compact JSON prototype needed 534 bytes for the same observations. With the same ten-byte v3 header and MTU 23 that takes six notifications instead of 54. At MTU 517 it takes one instead of two. This compares encodings on a fixed host example. The deployed v2 protocol transferred a whole snapshot, so these counts cannot establish a v2-to-v3 phone latency improvement. The largest possible generated section is 4641 bytes. Cache allocations use actual serialized lengths.

## Release evidence still required

Run [phone timing and recovery](../specs/companion.md) with the old matched pair and the new pair on both S3 boards. Include subscription before authentication, reconnect, failed sends, forced refresh, DHCP delay, simultaneous PTP, route and capture load, stale addresses and cancellation. Record first visible and final times per family, free heap, largest block, worker stack high-water marks and capture losses. Require earlier measured results on slow fixtures before releasing.

Verify [OTA](../specs/ota.md) and [compressed OTA](../specs/compression.md) with serial recovery available. Exercise the [paired upgrade and rollback](handover.md) and retained NVS. On P4 verify wired diagnostics, PTP, console and sleep transitions. Build success alone leaves these cases open.
