#!/bin/sh
# run_host_tests.sh -- build and run the test host's host tests on the M4
# with the host's C++ compiler (${CXX:-c++}), under address and
# undefined-behaviour sanitizers with no recovery. Pure files only
# (run_list). Output in <storage>/appliance/host_tests/.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
testhost=$(cd "$here/.." && pwd)
storage=${STXLIB_STORAGE:-/Volumes/Storage/stxlib_workers}
out=$storage/appliance/host_tests
compiler=${CXX:-c++}
mkdir -p "$out"
"$compiler" --version | head -1
flags="-std=c++20 -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all
       -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Werror"
# shellcheck disable=SC2086
"$compiler" $flags -o "$out/test_run_list" "$here/test_run_list.cpp" "$testhost/run_list.cpp"
status=0
"$out/test_run_list" || status=1
echo "run_host_tests: status=$status"
exit $status
