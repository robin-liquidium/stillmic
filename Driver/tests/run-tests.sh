#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
TMPDIR="$(mktemp -d)"
trap 'rm -rf "$TMPDIR"' EXIT
clang -std=c11 -Wall -Wextra -O2 test_nn_ring.c  ../Stillmic/nn_ring.c  -o "$TMPDIR/nn_ring_test"
clang -std=c11 -Wall -Wextra -O2 test_nn_clock.c ../Stillmic/nn_clock.c -o "$TMPDIR/nn_clock_test"
clang -std=c11 -Wall -Wextra -O2 test_nn_shm.c -I../../Sources/CDFN/include -o "$TMPDIR/nn_shm_test"
"$TMPDIR/nn_ring_test"
"$TMPDIR/nn_clock_test"
"$TMPDIR/nn_shm_test"
