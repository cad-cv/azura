#!/bin/bash
# Give an existing ext4 image a journal, in place and with no guest running.
# SIZE sets the journal in MiB, by default tune2fs picks one for the volume.
set -euo pipefail
disk=${1:?usage: add-journal.sh image}
test -f "$disk"
# QEMU locks the images it has open. Opening one for writing asks for the lock.
if ! qemu-io -f raw -c quit "$disk"; then
    echo "$disk is in use, stop the guest first" >&2
    exit 1
fi
if dumpe2fs -h "$disk" 2>/dev/null | grep -q '^Filesystem features:.* has_journal\( \|$\)'; then
    echo "$disk already has a journal"
    exit 0
fi
# One means that errors were found and corrected.
e2fsck -fp "$disk" || test $? = 1
tune2fs ${SIZE:+-J size="$SIZE"} -O has_journal "$disk"
e2fsck -fn "$disk"
