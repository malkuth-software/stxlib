#!/bin/sh
# grow-data.sh -- the test host's first boot: the data partition grown to
# the end of the medium, once (testhost-appliance.conf, before /data is
# mounted; installed as /etc/stx/grow-data.sh). The image is written small
# (LAYOUT.md: the data partition is not grown to the medium by the image),
# and the jobs' binaries need the room. growfs(8) grows an unmounted file
# system; GEOM's write guard (kern.geom.debugflags) is lifted for the
# resize only, while the root slot on the same medium is mounted
# read-only. A marker on the user partition makes it once; a failed resize
# leaves no marker and is tried again at the next boot, and the partition
# keeps its old size meanwhile (gpart and growfs change nothing on error).
#   Pi 4: MBR slice 4 of mmcsd0.  GPT boards: the partition labelled stxdata.
set -u
marker=/user/stx/data-grown
[ ! -f "$marker" ] || exit 0
/sbin/sysctl kern.geom.debugflags=16 >/dev/null
status=1
if [ -c /dev/mmcsd0s4 ]; then
    /sbin/gpart resize -i 4 mmcsd0 && /sbin/growfs -y /dev/mmcsd0s4 && status=0
else
    where=$(/sbin/gpart show -l | /usr/bin/awk '/^=>/ {disk = $4} $4 == "stxdata" {print $3, disk; exit}')
    index=${where% *}
    disk=${where#* }
    if [ -n "$where" ]; then
        # A disk larger than the image (the VM's overlay) has its GPT backup
        # header in the middle: recovered first, or the resize is refused.
        /sbin/gpart recover "$disk" >/dev/null 2>&1 || true
        /sbin/gpart resize -i "$index" "$disk" && /sbin/growfs -y /dev/gpt/stxdata && status=0
    fi
fi
/sbin/sysctl kern.geom.debugflags=0 >/dev/null
if [ "$status" -eq 0 ]; then
    : > "$marker"
    echo "grow-data: grown"
else
    echo "grow-data: not grown (tried again at the next boot)"
fi
exit 0
