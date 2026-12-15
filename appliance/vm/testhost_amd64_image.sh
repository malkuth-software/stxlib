#!/bin/sh
# testhost_amd64_image.sh -- the x86-64 test-host image (appliance/
# C2_DESIGN.md, "Test host"), which the NUC boots under KVM for the
# freebsd-x86_64 job (template_harness runner/freebsd-pi/amd64-vm.sh):
# amd64_image.sh with the test host's factory configuration, tools,
# programs and growth script, as testhost_pi4_image.sh. Writes
#   <storage>/appliance/amd64/stxlib-amd64-testhost.img
#   <storage>/appliance/amd64/stxlib-amd64-testhost.img.sha256
# Environment: as amd64_image.sh. --boot as there.
set -eu
cd "$(dirname "$0")"
disk_dir=$(cd ../disk && pwd)
etc=$(mktemp -d)
trap 'rm -rf "$etc"' EXIT
cp "$disk_dir/grow-data.sh" "$etc/grow-data.sh"
STXLIB_APPLIANCE_CONF=$disk_dir/testhost-appliance.conf \
STXLIB_IMAGE_NAME=stxlib-amd64-testhost \
STXLIB_EXTRA_MANIFEST=$disk_dir/root_manifest_tools.txt \
STXLIB_EXTRA_PROGRAMS="stxctl stxconfd stxtest stxdiag" \
STXLIB_ETC_STX=$etc \
    sh amd64_image.sh "$@"
