#!/bin/sh
# Proves src/audio/resampler_control.h with CBMC (6.11 at acceptance). Every property must report SUCCESS.
# Run from this directory on a host with cbmc on PATH (the M4: /opt/homebrew/bin).
set -e
cd "$(dirname "$0")"
cbmc --version
for f in prove_up prove_dec prove_read prove_io prove_move; do
  echo "== $f"
  cbmc cbmc_control.c --function $f --bounds-check --pointer-check --signed-overflow-check --unsigned-overflow-check \
    --conversion-check --div-by-zero-check --undefined-shift-check --unwind 5 --unwinding-assertions 2>&1 |
    grep -E "^\*\* |VERIFICATION|FAILURE|failed|error" | tail -6
done
