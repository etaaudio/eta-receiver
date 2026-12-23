#!/bin/sh
# Builds and runs every shared-code test. ponytail: stands in until linux/Makefile (item 31).
# On a Raspberry Pi 4 (39-bit address space) AddressSanitizer can't start: run with SAN=undefined.
set -e
cd "$(dirname "$0")/.."
OUT=${TMPDIR:-/tmp}/eta-tests; mkdir -p "$OUT"
SAN=${SAN:-address,undefined}
CC="${CC:-cc} -std=c11 -Wall -Wextra -Werror -I common -fsanitize=$SAN -fno-sanitize-recover=all -g"
$CC common/eta_proto.c tests/test_proto.c -o "$OUT/test_proto"
$CC -O2 common/eta_timeline.c tests/test_timeline.c -o "$OUT/test_timeline"
$CC -O2 common/eta_clock.c tests/test_clock.c -o "$OUT/test_clock" -lm
$CC -O2 common/eta_sync.c tests/test_sync.c -o "$OUT/test_sync" -lm
$CC common/eta_proto.c common/eta_format.c tests/test_format.c -o "$OUT/test_format"
$CC common/eta_proto.c common/eta_format.c common/eta_testsignal.c tests/test_testsignal.c -o "$OUT/test_testsignal"
$CC tests/test_drv_point.c -o "$OUT/test_drv_point"
$CC tests/test_buffer_fit.c -o "$OUT/test_buffer_fit"
$CC common/eta_conf.c tests/test_conf.c -o "$OUT/test_conf"
$CC -D_GNU_SOURCE common/eta_proto.c linux/eta-rx/peers.c tests/test_rx_peers.c -o "$OUT/test_rx_peers"
$CC -D_GNU_SOURCE common/eta_proto.c common/eta_format.c linux/eta-rx/ring.c tests/test_ring.c -o "$OUT/test_ring"
${CC%% *} -std=c11 -Wall -Wextra -Werror -I common -fsanitize=thread -g -O1 common/eta_histo.c tests/test_histo.c -o "$OUT/test_histo" -lpthread
for t in proto timeline clock sync format testsignal histo conf rx_peers ring drv_point buffer_fit; do echo "== $t"; "$OUT/test_$t"; done
