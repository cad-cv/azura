#!/bin/bash
# Build an ext4 disk without privileges. The optional second
# argument is a newc console archive to install as the boot filesystem.
# IMG_SIZE sets the sparse image size, 512M by default to keep tests fast.
# JOURNAL=0 leaves out the journal. LOGIN=1 puts a login prompt on the console
# and on the screen, otherwise both open a root shell. The kernel argument
# autologin overrides that, see user/console.c.
# SETUP is a command that gets the staged root last. FEATURES and MKFS_OPTIONS
# replace what mkfs is told besides the journal, SSH=1 installs a server.
set -euo pipefail
image=${1:-build/disk.img}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
# The modes of the staged files are those of the disk. /tmp of a GitHub Codespace
# has a default ACL that takes bits away, and a umask would do the same.
umask 022
python3 scripts/plain_dir.py "$work"
mkdir "$work/root"
if [[ -n ${ROOT_TREE:-} ]]; then cp -a "$ROOT_TREE/." "$work/root/"; fi
if [[ -n ${2:-} ]]; then
    (cd "$work/root" && cpio --quiet -id) < "$2"
    # Only the boot archive checks and mounts the disk.
    rm -f "$work/root/init" "$work/root/sbin/e2fsck" "$work/root/sbin/resize2fs"
    if [[ ${LOGIN:-0} == 1 ]]; then
        [[ -e "$work/root/usr/libexec/bbsuid" ]] || { echo "LOGIN=1 needs USERS=1" >&2; exit 1; }
        echo '2:2345:respawn:/sbin/console screen' >> "$work/root/etc/inittab"
    fi
    if [[ -d "$work/root/newroot" ]]; then rmdir "$work/root/newroot"; fi
    # Read live DHCP DNS via proc even on a read-only ext4 root.
    if [[ -f "$work/root/etc/nsswitch-free" ]]; then
        ln -sfn /proc/net/resolv.conf "$work/root/etc/resolv.conf"
    fi
fi
mkdir -p "$work/root"/{tmp,run,dev,proc,sys,mnt}
prefix=()
if [[ ${APK_ROOT:-} == 1 ]]; then
    mv "$work/root" "$work/base"
    python3 scripts/apk.py install "$work/base" "$work/root"
fi
if [[ ${APK_ROOT:-} == 1 || ${LOGIN:-0} == 1 ]]; then
    # Set-user-ID programs such as login must belong to root.
    prefix=(fakeroot bash -ec 'chown -hR 0:0 "$1"; shift; "$@"' _ "$work/root")
fi
# After the packages, so that no upgrade takes the prompt away.
if [[ ${LOGIN:-0} == 1 ]]; then touch "$work/root/etc/console-login"; fi
if [[ -n ${SETUP:-} ]]; then $SETUP "$work/root"; fi
truncate -s 0 "$image"
truncate -s "${IMG_SIZE:-512M}" "$image"
journal=has_journal
if [[ ${JOURNAL:-1} == 0 ]]; then journal=^has_journal; fi
"${prefix[@]}" mkfs.ext4 -q -F -b 4096 -d "$work/root" \
    -O "$journal,${FEATURES:-^metadata_csum,^64bit,extent,flex_bg,dir_index,huge_file,dir_nlink,extra_isize}" \
    ${MKFS_OPTIONS:-} "$image"
