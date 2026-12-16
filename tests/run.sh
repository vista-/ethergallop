#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
printf 'typedef int esp_err_t;\n' > "$tmp/esp_err.h"
cc -std=c11 -Wall -Werror -I"$tmp" -Icomponents/netdiag/include -Icomponents/netdiag \
    -Icomponents/ptp_probe -Icomponents/lldp tests/test_protocols.c \
    components/lldp/lldp_tlv.c components/ptp_probe/announce.c \
    components/netdiag/probe_packet.c components/netdiag/mtu_search.c -lm -o "$tmp/protocols"
"$tmp/protocols"
for test in tests/test_*.py; do
    echo "$test"
    python3 "$test"
done
