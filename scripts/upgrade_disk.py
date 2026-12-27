#!/usr/bin/env python3
"""Bring an existing apk disk to the current console-base and GNU coreutils.
main stages a signed package with debugfs, boots the disk once to install it
with the guest's own apk and checks the result. The original is kept beside it.
"""
import os
from pathlib import Path
import re
import select
import subprocess as sp
import sys
import tempfile
import time

import apk

sys.path.append("tests")
import machine
import plain_dir

# Runs in the guest. Only links that still name BusyBox are moved.
SCRIPT = f'''#!/bin/busybox sh
set -e
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
cp /upgrade/local.rsa.pub /etc/apk/keys/local.rsa.pub
/sbin/apk.static --no-progress --no-network add /upgrade/console-base-{apk.BASE_VERSION}.apk || echo "[upgrade] apk reported errors, checking"
# An older broken package makes apk exit 1 even if this one was installed.
/sbin/apk.static info -v | /bin/busybox grep -qx console-base-{apk.BASE_VERSION}
# Hash pins from the first install would block upgrades of these packages.
/bin/busybox sed -i 's/^\\([a-z-]*\\)><Q1.*/\\1/' /etc/apk/world
while read -r link target; do
    old=/bin/${{link##*/}}
    if [ "$link" != "$old" ] && [ "$(/bin/busybox readlink "$old")" = busybox ]; then
        /bin/busybox rm "$old"
    fi
done </{apk.FALLBACKS}
sleep 5
/sbin/apk.static --no-progress update
/sbin/apk.static --no-progress add coreutils || echo "[upgrade] repairing packages"
/sbin/apk.static --no-progress fix
/sbin/apk.static --no-progress add
sha256sum --version | /bin/busybox grep GNU
rm -r /upgrade /etc/apk/keys/local.rsa.pub
sync
echo "[upgrade] result: good"
'''


def debugfs(disk, *requests):
    for request in requests:
        report = sp.run(['debugfs', '-w', '-R', request, disk], check=True, text=True,
                        stdout=sp.PIPE, stderr=sp.STDOUT).stdout
        # debugfs exits 0 on failure. Success prints the version and maybe an inode.
        extra = [line for line in report.splitlines()[1:] if not line.startswith('Allocated inode')]
        if extra:
            raise SystemExit('\n'.join(extra))


# Run a script that is on the disk. It ends with "[tag] result: good".
def boot(disk, script='/upgrade/run.sh', tag='upgrade', memory='1G'):
    guest = sp.Popen(machine.command(['qemu-system-aarch64', '-M', 'virt,gic-version=2', '-cpu', 'cortex-a72', '-smp', '4',
                      '-m', memory, '-global', 'virtio-mmio.force-legacy=false', '-device', 'virtio-rng-device',
                      '-display', 'none', '-serial', 'stdio', '-kernel', 'build/kernel.elf',
                      '-append', 'root=/dev/vda', '-netdev', 'user,id=n0',
                      '-device', 'virtio-net-device,netdev=n0',
                      '-drive', f'file={disk},if=none,format=raw,id=d0',
                      '-device', 'virtio-blk-device,drive=d0']), stdin=sp.PIPE, stdout=sp.PIPE)

    def read(pattern, seconds):
        text, end = '', time.monotonic() + seconds
        while not re.search(pattern, text):
            if not select.select([guest.stdout], [], [], max(0, end - time.monotonic()))[0]:
                raise SystemExit(f'guest timed out, {disk} is incomplete')
            data = os.read(guest.stdout.fileno(), 8192)
            if not data:
                break
            data = data.decode(errors='replace').replace('\r', '')
            print(data, end='', flush=True)
            text += data
        return text

    try:
        read(r'# $', 300)
        guest.stdin.write(f'/bin/busybox sh {script}; echo "[{tag}] exit $?"\n'.encode())
        guest.stdin.flush()
        good = f'[{tag}] result: good\n[{tag}] exit 0\n' in read(rf'\[{tag}\] exit \d+\n', 900)
        guest.stdin.write(b'exec poweroff -f\n')
        guest.stdin.flush()
        guest.wait(30)
        return good
    finally:
        guest.kill()


def main(disk):
    disk = Path(disk)
    backup = disk.with_name(disk.name + '.before-upgrade')
    if backup.exists():
        raise SystemExit(f'{backup} exists, move it away first')
    # QEMU holds a lock on the image of a running guest.
    sp.run(['qemu-img', 'info', disk], check=True, stdout=sp.DEVNULL)
    part = disk.with_name(disk.name + '.upgrade')
    sp.run(['cp', '--sparse=always', '--reflink=auto', disk, part], check=True)
    # Preen exits 1 after a successful repair.
    if sp.run(['e2fsck', '-fp', part]).returncode > 1:
        raise SystemExit(f'e2fsck cannot repair {disk} by itself, run e2fsck -f on it')
    with tempfile.TemporaryDirectory() as tmp:
        plain_dir.plain(tmp)
        os.umask(0o022)
        work = Path(tmp)
        tree = work / 'tree'
        tree.mkdir()
        sp.run(['cpio', '--quiet', '-id'], cwd=tree, check=True, stdin=open('build/console.cpio', 'rb'))
        for name in ('init', 'sbin/e2fsck'):
            (tree / name).unlink()
        (tree / 'newroot').rmdir()
        (tree / 'etc/resolv.conf').unlink()
        (tree / 'etc/resolv.conf').symlink_to('/proc/net/resolv.conf')
        key = apk.keypair(work, work / 'keys')
        base, _ = apk.console_base(key, work, tree)
        (work / 'run.sh').write_text(SCRIPT)
        debugfs(part, 'mkdir /upgrade', f'write {base} /upgrade/{base.name}',
                f'write {work}/keys/local.rsa.pub /upgrade/local.rsa.pub', f'write {work}/run.sh /upgrade/run.sh')
    good = boot(part)
    sp.run(['e2fsck', '-fn', part], check=True)
    if not good:
        raise SystemExit(f'upgrade failed, {disk} is unchanged and {part} holds the attempt')
    disk.rename(backup)
    part.rename(disk)
    print(f'Upgraded {disk}. The old disk is {backup}')


if __name__ == '__main__':
    main(sys.argv[1])
