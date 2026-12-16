#!/bin/sh
set -eu
cd "$(dirname "$0")"
if [ "$(nanopb_generator --version)" != "nanopb-0.4.9.3" ]; then
    echo "Expected nanopb 0.4.9.3. See docs/refactor/verification.md" >&2
    exit 1
fi
protoc -I . --nanopb_out=../components/ble_gatt/generated report.proto
