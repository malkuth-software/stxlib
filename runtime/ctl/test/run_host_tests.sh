#!/bin/sh
# run_host_tests.sh -- build and run stxctl's host tests on the M4 with the
# host's C++ compiler (${CXX:-c++}), under address and undefined-behaviour
# sanitizers with no recovery. Pure files only: ctl_paths, the web
# service's config_edit and the boot configuration's parser.
# Output in <storage>/appliance/host_tests/. Exit status 0 only when every
# suite passes.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
ctl=$(cd "$here/.." && pwd)
runtime=$(cd "$ctl/.." && pwd)
storage=${STXLIB_STORAGE:-/Volumes/Storage/stxlib_workers}
out=$storage/appliance/host_tests
compiler=${CXX:-c++}
mkdir -p "$out"
"$compiler" --version | head -1
flags="-std=c++20 -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all
       -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Werror"
# shellcheck disable=SC2086
"$compiler" $flags -o "$out/test_ctl_paths" "$here/test_ctl_paths.cpp" "$ctl/ctl_paths.cpp" \
    "$runtime/web/config_edit.cpp" "$runtime/supervisor/config/boot_config.cpp"
status=0
"$out/test_ctl_paths" || status=1
echo "run_host_tests: status=$status"
exit $status
