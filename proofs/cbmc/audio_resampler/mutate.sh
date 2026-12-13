#!/bin/sh
# The proofs must fail when the header is wrong. Each line: a wrong edit, and the proof that has to catch it.
# Every line must print VERIFICATION FAILED.
cd "$(dirname "$0")"
header=../../../src/audio/resampler_control.h
try() { name=$1; fn=$2; pat=$3; rep=$4
  mkdir -p mut/src/audio mut/proofs/cbmc/audio_resampler
  sed "s|$pat|$rep|" "$header" > mut/src/audio/resampler_control.h
  cp cbmc_control.c mut/proofs/cbmc/audio_resampler/
  cmp -s "$header" mut/src/audio/resampler_control.h && { echo "$name: EDIT DID NOT APPLY"; return; }
  r=$(cd mut/proofs/cbmc/audio_resampler && cbmc cbmc_control.c --function $fn --bounds-check --pointer-check \
      --signed-overflow-check --unsigned-overflow-check --conversion-check --unwind 5 2>&1 | grep -E "VERIFICATION")
  echo "$name -> $fn: $r"; }
try "up history one short"        prove_up   "return (2 \* n + 1 + 3) \& ~3;" "return 2 * n;"
try "up count ignores x2 output"  prove_up   "rs_min((\*in).len, rs_free(out) / 2) \& ~3" "rs_min((*in).len, rs_free(out)) \& ~3"
try "dec count ignores /2 input"  prove_dec  "rs_min((\*in).len / 2, rs_free(out)) \& ~3" "rs_min((*in).len, rs_free(out)) \& ~3"
try "dec history two short"       prove_dec  "return 4 \* n + 4;" "return 4 * n;"
try "read allows one cell more"   prove_read "ci\[3\] + 4 <= (\*u).len" "ci[3] + 3 <= (*u).len"
try "read ignores output room"    prove_read " \&\& rs_free(v) >= 4" ""
try "drop may exceed the fifo"    prove_read "return rs_min((\*r).cell, (\*u).len);" "return (*r).cell;"
try "take ignores the room"       prove_io   "want < (uint64_t)room ? (int32_t)want : room" "(int32_t)want"
rm -rf mut
