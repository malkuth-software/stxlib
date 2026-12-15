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
# It runs in the background (testhost-appliance.conf): growfs over a whole
# card takes longer than an init run may (run_timeout_ms, 10 s), and a run
# killed there left growfs writing while init mounted /data, which failed.
# It ends, grown or not, by writing /user/stx/grow-done, which init waits
# for before it mounts /data.
#   Pi 4: MBR slice 4 of mmcsd0.  GPT boards: the partition labelled stxdata.
set -u
marker=/user/stx/data-grown
done_file=/user/stx/grow-done
if [ -f "$marker" ]; then
    : > "$done_file"
    exit 0
fi
/sbin/sysctl kern.geom.debugflags=16 >/dev/null
status=1
if [ -c /dev/mmcsd0s4 ]; then
    /sbin/gpart resize -i 4 mmcsd0 >/dev/null && /sbin/growfs -y /dev/mmcsd0s4 >/dev/null && status=0
else
    where=$(/sbin/gpart show -l | /usr/bin/awk '/^=>/ {disk = $4} $4 == "stxdata" {print $3, disk; exit}')
    index=${where% *}
    disk=${where#* }
    if [ -n "$where" ]; then
        # A disk larger than the image (the VM's overlay) has its GPT backup
        # header in the middle: recovered first, or the resize is refused.
        /sbin/gpart recover "$disk" >/dev/null 2>&1 || true
        /sbin/gpart resize -i "$index" "$disk" >/dev/null && /sbin/growfs -y /dev/gpt/stxdata >/dev/null && status=0
    fi
fi
/sbin/sysctl kern.geom.debugflags=0 >/dev/null
# The resize and growfs's close make GEOM taste the partition again, so the
# label node /dev/ufs/STXDATA goes and comes back: wait until it has been
# present for five checks in a row (at most 10 s) before init mounts it.
seen=0
tries=0
while [ "$seen" -lt 5 ] && [ "$tries" -lt 100 ]; do
    if [ -c /dev/ufs/STXDATA ]; then seen=$((seen + 1)); else seen=0; fi
    tries=$((tries + 1))
    /bin/sleep 0.1
done
[ "$seen" -ge 5 ] || echo "grow-data: /dev/ufs/STXDATA did not settle"
if [ "$status" -eq 0 ]; then
    : > "$marker"
    echo "grow-data: grown to $(/sbin/gpart list mmcsd0 2>/dev/null | /usr/bin/awk '/Name: mmcsd0s4/ {f=1} f && /Mediasize/ {print int($2 / 1048576) " MiB"; exit}')"
else
    echo "grow-data: not grown (tried again at the next boot)"
fi
: > "$done_file"
exit 0
