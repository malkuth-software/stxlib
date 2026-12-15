#!/bin/sh
# testhost_pi4_image.sh -- the Raspberry Pi 4 test-host image (appliance/
# C2_DESIGN.md, "Test host"): pi4_image.sh with the test host's factory
# configuration (disk/testhost-appliance.conf), its tools
# (disk/root_manifest_tools.txt), its programs (stxctl, stxconfd, stxtest,
# stxdiag, built by runtime/build_programs.sh beside the others), the data
# partition's growth script and the display lines for config.txt. Writes
#   <storage>/appliance/pi4/stxlib-pi4-testhost.img
#   <storage>/appliance/pi4/stxlib-pi4-testhost.img.sha256
# The SSH keys are not in the image: make-card.sh (template_harness
# runner/freebsd-pi/) writes them to the card's user partition.
# The image trusts the test host's system key (<storage>/appliance/keys/
# trust/) and carries the build's version, the UTC seconds of the build,
# so each build is newer than the last; testhost_system_package.sh then
# writes the signed system package of the same root, for a local update
# with stxctl system-install.
# Environment: as pi4_image.sh.
set -eu
cd "$(dirname "$0")"
disk_dir=$(cd ../disk && pwd)
etc=$(mktemp -d)
trap 'rm -rf "$etc"' EXIT
cp "$disk_dir/grow-data.sh" "$etc/grow-data.sh"
storage=${STXLIB_STORAGE:-/Volumes/Storage/stxlib_workers}
version=$(date -u +%s)
STXLIB_APPLIANCE_CONF=$disk_dir/testhost-appliance.conf \
STXLIB_IMAGE_NAME=stxlib-pi4-testhost \
STXLIB_EXTRA_MANIFEST=$disk_dir/root_manifest_tools.txt \
STXLIB_EXTRA_PROGRAMS="stxctl stxconfd stxtest stxdiag" \
STXLIB_ETC_STX=$etc \
STXLIB_SYSTEM_VERSION=$version \
STXLIB_TRUST_KEYS=$storage/appliance/keys/trust \
STXLIB_CONFIG_TXT=$disk_dir/config-txt-testhost \
    sh pi4_image.sh
sh testhost_system_package.sh "$version"
