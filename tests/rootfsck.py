# Boot the console image from clean, killed, damaged and unusable disks and
# check what /init does with each. main runs the cases in parallel guests.
from concurrent.futures import ThreadPoolExecutor
import contextlib
import io
import os
from pathlib import Path
import random
import re
import subprocess as sp
import tempfile
import threading
import traceback

import machine
from power import Console, clean

EMERGENCY = 'EMERGENCY SHELL'
output = threading.local()


class Log(io.TextIOBase):
    """Keep the prints of parallel cases apart."""

    def write(self, text):
        return output.text.write(text)


def debugfs(image, *requests):
    for request in requests:
        report = sp.run(['debugfs', '-w', '-R', request, image], check=True, text=True,
                        stdout=sp.PIPE, stderr=sp.STDOUT).stdout
        # debugfs exits 0 on failure and always prints a version line.
        assert len(report.split('\n', 1)[1].strip()) == 0, report


def off(q):
    assert 'SYSTEM_OFF' in q.command('dmesg -n 8; exec poweroff -f', None)


def booted(boot, mode='rw'):
    assert '[init] checking /dev/vda' in boot and EMERGENCY not in boot
    assert f'[ext4] root=/dev/vda {mode}' in boot


def healthy(image):
    with Console(image) as q:
        boot = q.read()
        booted(boot)
        assert '/dev/vda: clean' in boot and 'repaired' not in boot
        mounts = q.command('cat /proc/mounts').splitlines()
        assert mounts[1] == '/dev/vda / ext4 rw,relatime 0 0', mounts
        assert sum(' / ' in line for line in mounts) == 1
        if machine.X86:
            assert 'console=ttyS0 root=/dev/vda' in q.command('cat /proc/cmdline')
        else:
            assert 'console=ttyAMA0 root=/dev/vda' in q.command('cat /proc/cmdline')
        q.command('ls /init /newroot 2>&1', 'No such file')
        q.read()
        # Neither e2fsck nor a raw write may touch the mounted root.
        out = q.command('/fsck -p /dev/vda; echo code=$?')
        assert 'is mounted' in out and 'code=8' in out
        out = q.command('dd if=/dev/zero of=/dev/vda bs=4096 count=1; echo code=$?')
        assert 'busy' in out and 'code=1' in out
        off(q)
    clean(image)
    with Console(image, 'ro') as q:
        booted(q.read(), 'ro')
        out = q.command('dd if=/dev/zero of=/dev/vda bs=4096 count=1; echo code=$?')
        assert 'busy' in out and 'code=1' in out
        off(q)
    clean(image)


def replaced(image):
    # Init runs from a deleted inode after an upgrade. Power-off frees it.
    with Console(image, 'loglevel=7') as q:
        booted(q.read())
        q.command('cp /sbin/init /sbin/new; mv /sbin/new /sbin/init; cp /bin/halt /bin/new; mv /bin/new /bin/halt')
        out = q.command('exec poweroff -f', None)
        assert 'ext4 remount ro' in out and 'sync failed' not in out and 'SYSTEM_OFF' in out
    clean(image)
    healthy(image)


def killed(image, found='recovering journal'):
    # Cut the guest off while it changes metadata. The next boot has to repair
    # the volume without help and keep everything that was synced before.
    for i in range(4):
        with Console(image) as q:
            boot = q.read()
            booted(boot)
            assert (found in boot) == (i > 0)
            if i:
                assert f'\nsynced {i - 1}\n' in q.command('cat /proof')
            q.command(f'echo synced {i} >/proof; sync')
            q.proc.stdin.write(b'n=0; while :; do n=$((n+1)); mkdir -p /w/$n; cp /bin/busybox /w/$n/a; '
                               b'mv /w/$n/a /w/$n/b; rm -rf /w/$((n-3)); sync; echo round-$n; done\n')
            q.proc.stdin.flush()
            q.read('round-3\n')
            threading.Event().wait(random.uniform(0, .3))
    with Console(image) as q:
        boot = q.read()
        booted(boot)
        assert found in boot and ('e2fsck repaired /dev/vda' in boot or 'journal' in found)
        assert '\nsynced 3\n' in q.command('cat /proof')
        off(q)
    clean(image)


def killed_plain(image):
    sp.run(['tune2fs', '-O', '^has_journal', image], check=True, stdout=sp.DEVNULL)
    killed(image, 'not cleanly unmounted')


def damaged(image):
    # A directory whose inode is gone leaves files that preen will not touch.
    debugfs(image, 'clri /victim', 'ssv state 0')
    with Console(image) as q:
        boot = q.read()
        assert 'RUN fsck MANUALLY' in boot and '(exit code 4)' in boot and EMERGENCY in boot
        assert 'root=/dev/vda r' not in boot
        assert '/dev/vda' not in q.command('cat /proc/mounts').partition('\n')[2]
        # A disk mounted by hand must not be checked behind the user's back.
        q.command('mount -t ext4 -o ro /dev/vda /mnt && ls /mnt/etc/inittab', '\n/mnt/etc/inittab')
        q.read()
        assert 'already mounted' in q.command('exit', EMERGENCY)
        q.read()
        out = q.command('umount /mnt; e2fsck -fy /dev/vda; echo code=$?')
        assert 'lost+found' in out and 'code=1\n' in out
        boot = q.command('exit')
        booted(boot)
        assert '/dev/vda: clean' in boot
        assert re.search(r'^#\d+$', q.command('ls /lost+found'), re.M)
        off(q)
    clean(image)


def unreadable(image):
    with image.open('r+b') as disk:
        disk.seek(1024)
        disk.write(bytes(1024))
    with Console(image) as q:
        boot = q.read()
        assert 'Bad magic number' in boot and '(exit code 8)' in boot and EMERGENCY in boot
        # e2fsck finds the backup superblock and the disk boots again.
        assert 'code=1\n' in q.command('e2fsck -fy -b 32768 -B 4096 /dev/vda; echo code=$?')
        booted(q.command('exit'))
        off(q)
    clean(image)


def unusable(image):
    before = image.read_bytes()[:1 << 20]
    with Console(image, 'root=/dev/vdb') as q:
        boot = q.read()
        assert 'root device /dev/vdb: No such file' in boot and EMERGENCY in boot
        assert 'checking' not in boot
        q.command('exec poweroff -f', None)
    with Console(image, 'root=/dev/null') as q:
        assert 'not a block device' in q.read()
        q.command('exec poweroff -f', None)
    assert image.read_bytes()[:1 << 20] == before
    debugfs(image, 'rm /sbin/init')
    with Console(image) as q:
        boot = q.read()
        assert 'no executable /sbin/init' in boot and EMERGENCY in boot
        assert '/dev/vda' not in q.command('cat /proc/mounts').partition('\n')[2]
        q.command('exec poweroff -f', None)
    clean(image)


# The root on the second partition of a USB disk, next to a virtio disk.
def usb(image):
    stick, start = image.with_suffix('.stick'), 40 << 20
    size = image.stat().st_size
    with stick.open('wb') as f:
        f.truncate(start + size + (1 << 20))
    sp.run(['sfdisk', '-q', stick], check=True, text=True,
           input=f'label: gpt\nstart=2048, size=65536\nstart={start // 512}, size={size // 512}\n')
    sp.run(['dd', f'if={image}', f'of={stick}', 'bs=1M', f'seek={start >> 20}', 'conv=notrunc,sparse', 'status=none'], check=True)
    backend = ['-drive', f'file={stick},if=none,format=raw,id=usb', '-device', 'qemu-xhci']
    kinds = [['-device', 'usb-storage,drive=usb'], ['-device', 'usb-uas,id=uas', '-device', 'scsi-hd,bus=uas.0,drive=usb']]
    for i, kind in enumerate(kinds):
        with Console(image, 'root=/dev/sda2', extra=backend + kind) as q:
            boot = q.read()
            assert '[init] checking /dev/sda2' in boot and '[ext4] root=/dev/sda2 rw' in boot and EMERGENCY not in boot
            assert ('UAS' in q.command('dmesg | grep usb:')) == bool(i)
            assert q.command('cat /proc/mounts').splitlines()[1] == '/dev/sda2 / ext4 rw,relatime 0 0'
            q.command('ls /dev/vda', 'No such file')
            q.read()
            q.command(f'for i in 1 2 3 4 5 6 7 8; do cat /bin/busybox; done >/data{i}; sync')
            sums = [re.search(r'^[0-9a-f]{32}', q.command(f'md5sum /data{n}'), re.M)[0] for n in range(i + 1)]
            assert len(set(sums)) == 1
            off(q)
    with Console(image, 'root=/dev/sda3', extra=backend + kinds[0]) as q:
        boot = q.read()
        assert 'waiting for /dev/sda3' in boot and EMERGENCY in boot
        q.command('exec poweroff -f', None)
    sp.run(['dd', f'if={stick}', f'of={image}', 'bs=1M', f'skip={start >> 20}', f'count={size >> 20}', 'conv=sparse',
            'status=none'], check=True)
    clean(image)


def run(case, base, work):
    output.text = io.StringIO()
    image = work / f'{case.__name__}.img'
    try:
        sp.run(['cp', '--sparse=always', base, image], check=True)
        case(image)
        return True, output.text.getvalue()
    except Exception:
        return False, output.text.getvalue() + traceback.format_exc()


def main():
    cases = (healthy, replaced, killed, killed_plain, damaged, unreadable, unusable, usb)
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        tree = work / 'tree'
        (tree / 'victim').mkdir(parents=True)
        (tree / 'victim/file').write_text('orphan')
        (tree / 'fsck').write_bytes(Path('build/e2fsprogs/e2fsck').read_bytes())
        (tree / 'fsck').chmod(0o755)
        base = work / 'base.img'
        sp.run(['scripts/mkimg.sh', base, 'build/console.cpio'], check=True,
               env=dict(os.environ, ROOT_TREE=str(tree)))
        with contextlib.redirect_stdout(Log()), ThreadPoolExecutor() as pool:
            results = list(pool.map(lambda case: run(case, base, work), cases))
    for case, (good, text) in zip(cases, results):
        print(f'==== {case.__name__} {"ok" if good else "failed"}', text, sep='\n')
    failed = [case.__name__ for case, (good, _) in zip(cases, results) if not good]
    if failed:
        raise SystemExit(f'FAIL root_fsck ({", ".join(failed)})')
    print('PASS root_fsck')


if __name__ == '__main__':
    main()
