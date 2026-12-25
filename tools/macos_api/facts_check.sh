#!/bin/sh
# Builds src/hosted/macos/api/check/ and compares what the two sides say.
#
#   facts_check.sh native <arch> <out>   on a Mac: facts_check.mm against the SDK
#                                        (PIN.json's), built and run; prints the facts
#   facts_check.sh cross <arch> <exe>    anywhere: layout_check.mm syntax-only and
#                                        facts_check.mm built against the generated
#                                        headers and linked by name; the program
#                                        goes to a Mac to be run
#   facts_check.sh run <exe> <out>       on a Mac: runs a cross-built facts program
#                                        (x86_64 under Rosetta on an arm64 Mac)
#   facts_check.sh compare <a> <b>       the two outputs must be identical
#
# Environment: STXMAC_LLVM_BIN (LLVM 23.1.7's bin; default clang's on PATH),
# STXMAC_RUNTIMES_PREFIX (cross: tools/macos_runtimes's prefix for <arch>).
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
api=$root/src/hosted/macos/api
mode=$1
llvm_bin=${STXMAC_LLVM_BIN:-$(dirname "$(command -v clang)")}

case "$mode" in
native)
    arch=$2; out=$3
    sdk=${STXMAC_SDK:-$(python3 -I "$here/generate.py" --sdk-path)}
    work=$(mktemp -d)
    frameworks=$(python3 -I -c "import json,sys; print(' '.join('-framework ' + f for f in json.load(open(sys.argv[1]))['frameworks']))" "$here/PIN.json")
    # shellcheck disable=SC2086
    "$llvm_bin/clang++" -target "$arch-apple-macos14.0" -isysroot "$sdk" -x objective-c++ -std=gnu++20 -fobjc-arc \
        -Wno-everything "$api/check/facts_check.mm" -o "$work/facts" $frameworks -lobjc
    if [ "$arch" = x86_64 ] && [ "$(uname -m)" = arm64 ]; then arch -x86_64 "$work/facts" > "$out"; else "$work/facts" > "$out"; fi
    rm -rf "$work"
    echo "facts_check: native $arch -> $out ($(wc -l < "$out") lines)"
    ;;
cross)
    arch=$2; exe=$3
    : "${STXMAC_RUNTIMES_PREFIX:?set STXMAC_RUNTIMES_PREFIX to the runtimes for $arch}"
    resource=$("$llvm_bin/clang" -print-resource-dir)
    work=$(mktemp -d)
    printf '{"CanonicalName": "macosx", "Version": "%s"}\n' \
        "$(python3 -I -c "import json,sys; print(json.load(open(sys.argv[1]))['sdk_version'])" "$api/GENERATION.json")" \
        > "$work/SDKSettings.json"
    flags="--no-default-config -target $arch-apple-macos14.0 -isysroot $work -nostdinc -nostdinc++ \
        -isystem $STXMAC_RUNTIMES_PREFIX/include/c++/v1 -isystem $resource/include -isystem $api/include \
        -x objective-c++ -std=gnu++20 -fobjc-arc -fno-objc-msgsend-class-selector-stubs -Wno-everything"
    # shellcheck disable=SC2086
    "$llvm_bin/clang++" $flags -fsyntax-only "$api/check/layout_check.mm"
    # The same layout read as C++, C and Objective-C (generate.py layout_check).
    # shellcheck disable=SC2086
    "$llvm_bin/clang++" $(echo "$flags" | sed 's/-x objective-c++/-x c++/; s/-fobjc-arc//; s/-fno-objc-msgsend-class-selector-stubs//') \
        -fsyntax-only "$api/check/layout_check.cpp"
    c_flags="--no-default-config -target $arch-apple-macos14.0 -isysroot $work -nostdinc \
        -isystem $resource/include -isystem $api/include -Wno-everything"
    # shellcheck disable=SC2086
    "$llvm_bin/clang" $c_flags -x c -std=gnu17 -fsyntax-only "$api/check/layout_check.c"
    # shellcheck disable=SC2086
    "$llvm_bin/clang" $c_flags -x objective-c -std=gnu17 -fobjc-arc -fsyntax-only "$api/check/layout_check.m"
    # shellcheck disable=SC2086
    "$llvm_bin/clang++" $flags -c "$api/check/facts_check.mm" -o "$work/facts_check.o"
    python3 -I "$here/link_by_name.py" --table "$api/install_names.json" --arch "$arch" --minimum 14.0 \
        --nm "$llvm_bin/llvm-nm" --work "$work/requests" -- \
        "$llvm_bin/clang++" --no-default-config -target "$arch-apple-macos14.0" -isysroot "$work" -fuse-ld=lld \
        --ld-path="$llvm_bin/ld64.lld" -nostdlib -Wl,-adhoc_codesign "$work/facts_check.o" \
        "$STXMAC_RUNTIMES_PREFIX/lib/libc++.a" "$STXMAC_RUNTIMES_PREFIX/lib/libc++abi.a" \
        "$STXMAC_RUNTIMES_PREFIX/lib/libunwind.a" "$STXMAC_RUNTIMES_PREFIX/lib/libclang_rt.osx.a" -o "$exe"
    rm -rf "$work"
    echo "facts_check: cross $arch -> $exe (layout_check.mm, .cpp, .c and .m compiled)"
    ;;
run)
    exe=$2; out=$3
    case "$(file "$exe")" in
    *x86_64*) if [ "$(uname -m)" = arm64 ]; then arch -x86_64 "$exe" > "$out"; else "$exe" > "$out"; fi ;;
    *) "$exe" > "$out" ;;
    esac
    echo "facts_check: ran $exe -> $out ($(wc -l < "$out") lines)"
    ;;
compare)
    if cmp -s "$2" "$3"; then
        echo "facts_check: identical ($(wc -l < "$2") lines)"
    else
        diff "$2" "$3" | head -60
        echo "facts_check: the generated headers and the SDK disagree" >&2
        exit 1
    fi
    ;;
*)
    echo "facts_check.sh native|cross|run|compare ..." >&2
    exit 2
    ;;
esac
