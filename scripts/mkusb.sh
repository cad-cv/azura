#!/bin/bash
# Wrap an ext4 root image into a GPT disk that x86_64 UEFI firmware boots by
# itself: an EFI system partition with the kernel, then the root. Written to a
# USB stick it is /dev/sda for the kernel. Usage: mkusb.sh image root kernel.efi
# ARGS adds to the command line. ANYWHERE=1 names the root by the UUID of its
# partition, so that the disk may have any name. Needs no privileges.
set -euo pipefail
image=${1:?usage: mkusb.sh image root.img kernel.efi} root=${2:?} kernel=${3:?}
esp=64 # MiB, behind 1 MiB for the table
size=$(($(stat -c %s "$root") >> 20))
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
truncate -s "${esp}M" "$work/esp"
mformat -i "$work/esp" -F -v AZURA ::
mmd -i "$work/esp" ::/EFI ::/EFI/BOOT
uuid=$(cat /proc/sys/kernel/random/uuid)
device=/dev/sda2
if [[ ${ANYWHERE:-0} == 1 ]]; then device=PARTUUID=$uuid; fi
printf 'root=%s%s\n' "$device" "${ARGS:+ $ARGS}" >"$work/cmdline.txt"
mcopy -i "$work/esp" "$kernel" ::/EFI/BOOT/BOOTX64.EFI
mcopy -i "$work/esp" "$work/cmdline.txt" ::/EFI/BOOT/cmdline.txt
truncate -s 0 "$image"
truncate -s "$((esp + size + 2))M" "$image"
sfdisk -q "$image" <<END
label: gpt
start=1MiB, size=${esp}MiB, type=uefi, name=boot
start=$((esp + 1))MiB, size=${size}MiB, name=root, uuid=$uuid
END
dd if="$work/esp" of="$image" bs=1M seek=1 conv=notrunc,sparse status=none
dd if="$root" of="$image" bs=1M seek=$((esp + 1)) conv=notrunc,sparse status=none
