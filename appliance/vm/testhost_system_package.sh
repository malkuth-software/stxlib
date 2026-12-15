#!/bin/sh
# testhost_system_package.sh -- the signed system package of the Pi 4
# test-host image just built (testhost_pi4_image.sh), for a local update
# on a running unit (owner, 2026-12-15: devices like this are always
# locally formattable and updatable):
#
#   scp <storage>/appliance/pi4/stxlib-pi4-testhost-system.stxpkg \
#       stx-pi4:/user/stx/staging/system.img
#   ssh stx-pi4 stxctl system-install
#
# The package is root slot A of the image, relabelled STXROOTNEW (stxpkg
# refuses an image that names a root slot and sets the slot's label after
# the read-back), as the package "system" with the image's version
# (/etc/stx/version), signed with the test host's system key. The unit
# installs it into its inactive slot, reboots into it, and falls back
# after three failed boots (appliance/C2_DESIGN.md, "System updates").
#
# The key: <storage>/appliance/keys/testhost-system.pem (mode 600, made once
# in the build VM with make_package.sh keygen; it stays on the M4), its
# public half in <storage>/appliance/keys/trust/, which the image trusts
# (STXLIB_TRUST_KEYS). The key reaches the build VM only through the
# session's local HTTP server and is deleted there after signing.
#
#   testhost_system_package.sh <version>
#
# Writes <storage>/appliance/pi4/stxlib-pi4-testhost-system.stxpkg and its
# .sha256. Environment: STXLIB_STORAGE (the storage root).
set -eu
cd "$(dirname "$0")"
[ $# -eq 1 ] || { echo "usage: testhost_system_package.sh <version>" >&2; exit 2; }
version=$1
case $version in ''|0*|*[!0-9]*) echo "testhost_system_package: bad version $version" >&2; exit 2 ;; esac
storage=${STXLIB_STORAGE:-/Volumes/Storage/stxlib_workers}
image=$storage/appliance/pi4/stxlib-pi4-testhost.img
key=$storage/appliance/keys/testhost-system.pem
out=$storage/appliance/pi4/stxlib-pi4-testhost-system.stxpkg
[ -f "$image" ] || { echo "testhost_system_package: no image at $image" >&2; exit 2; }
[ -f "$key" ] || { echo "testhost_system_package: no key at $key" >&2; exit 2; }
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
serve=$work/serve
mkdir -p "$serve"
cp ../disk/make_package.sh "$serve/make_package.sh"
cp "$key" "$serve/key.pem"
cp "$image" "$work/disk.img"
package_sha=$(shasum -a 256 "$serve/make_package.sh" | cut -d' ' -f1)
rm -f "$out" "$out.sha256"
python3 guest_session.py --name k-pi4-build --firmware-timeout-ms 0 --timeout 300 \
    --commands sessions/system-package.txt --serve-dir "$serve" --appliance-disk "$work/disk.img" \
    --receive-file "$out" --define "package_sha256=$package_sha" --define "version=$version"
[ -s "$out" ] || { echo "testhost_system_package: the VM sent no package" >&2; exit 1; }
sha=$(shasum -a 256 "$out" | cut -d' ' -f1)
printf 'SHA256 (%s) = %s\n' "$(basename "$out")" "$sha" > "$out.sha256"
echo "testhost_system_package: $out version=$version bytes=$(stat -f %z "$out") sha256=$sha"
