#!/bin/sh
# Unit tests: sh tests/run.sh   (SAN=undefined on a Raspberry Pi 4: AddressSanitizer can't start there)
# Playing from a real sender is tested in ETA (tests/ci_loopback.sh), which has both ends.
set -e
cd "$(dirname "$0")/.."
OUT=${TMPDIR:-/tmp}/eta-receiver-tests; mkdir -p "$OUT"
SAN=${SAN:-address,undefined}
C=eta-protocol/common
CC="${CC:-cc} -std=c11 -Wall -Wextra -Werror -I $C -I eta-usb -fsanitize=$SAN -fno-sanitize-recover=all -g"
$CC -D_GNU_SOURCE $C/eta_proto.c linux/eta-rx/peers.c tests/test_rx_peers.c -o "$OUT/test_rx_peers"
$CC -D_GNU_SOURCE $C/eta_proto.c $C/eta_format.c linux/eta-rx/ring.c tests/test_ring.c -o "$OUT/test_ring"
T="rx_peers ring"
if [ "$(uname)" = Linux ]; then   # usbfs, ALSA's headers
    $CC -D_GNU_SOURCE $C/eta_proto.c $C/eta_format.c linux/eta-rx/ring.c tests/test_usb_out.c -o "$OUT/test_usb_out"; T="$T usb_out"
    $CC -D_GNU_SOURCE $C/eta_proto.c $C/eta_format.c linux/eta-rx/ring.c tests/test_alsa_out.c -o "$OUT/test_alsa_out"; T="$T alsa_out"
    $CC -D_GNU_SOURCE $C/eta_proto.c $C/eta_format.c linux/eta-rx/ring.c linux/eta-rx/ahead.c tests/test_ahead.c -o "$OUT/test_ahead"; T="$T ahead"
fi
for t in $T; do echo "== $t"; "$OUT/test_$t"; done
