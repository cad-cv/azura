#!/bin/bash
# Build a disk image for x86_64 EC2 instances: GPT, the kernel in an EFI system
# partition, and Alpine with an SSH server on a root that grows to its volume at
# boot. Usage: aws-image.sh image. AWS_SIZE is in MiB, for all of the disk.
# Never overwrites the image of a running guest or any other file it did not
# build: it writes a new file and renames it.
set -euo pipefail
umask 022 # sshd refuses directories that others may change
cd "$(dirname "$0")/.."

# mkimg.sh calls back with the staged root.
if [[ $1 == --root ]]; then
    root=$2
    install -D -m 755 user/aws/instance.sh "$root/usr/libexec/instance"
    install -m 755 build/imds "$root/sbin/imds"
    install -D -m 644 user/aws/sshd.conf "$root/etc/ssh/sshd_config.d/instance.conf"
    mkdir -p "$root/var/empty" "$root/var/lib" "$root/etc/ssh/authorized_keys"
    # The packages came without their scripts, which would add this account.
    echo 'sshd:x:22:22:sshd:/var/empty:/sbin/nologin' >>"$root/etc/passwd"
    echo 'sshd:x:22:' >>"$root/etc/group"
    echo 'sshd:!:0:0:99999:7:::' >>"$root/etc/shadow"
    echo 'ssh:2345:respawn:/usr/libexec/instance' >>"$root/etc/inittab"
    exit
fi

image=$1 size=${AWS_SIZE:-1024}
work=$(mktemp -d "$(dirname "$image")/aws-image.XXXXXX")
trap 'rm -rf "$work"' EXIT

# All that decides about the file system. With meta_bg the descriptors of new
# groups lie in these groups, so that growth to the largest volume moves no
# data, and a power failure during it leaves only a check to do. uninit_bg
# spares it from writing the tables of new inodes. With one inode for 16 KiB,
# the usual ratio, 64 TiB would have one more than ext4 can count.
export FEATURES=^metadata_csum,64bit,meta_bg,^resize_inode,uninit_bg,^orphan_file,extent,flex_bg,dir_index,huge_file,dir_nlink,extra_isize
export MKFS_OPTIONS='-J size=64 -i 32768'

SSH=1 python3 scripts/apk.py prepare
APK_ROOT=1 SSH=1 LOGIN=1 IMG_SIZE=$((size - 66))M SETUP="$PWD/scripts/aws-image.sh --root" \
    scripts/mkimg.sh "$work/root.img" build/console.cpio
ANYWHERE=1 ARGS=growroot scripts/mkusb.sh "$work/disk.img" "$work/root.img" build/kernel.efi
mv "$work/disk.img" "$image"
echo "$image: $size MiB"
