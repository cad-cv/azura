# NVMe disks as EBS volumes: the firmware starts from one, the kernel finds its
# root by PARTUUID. Next to it a disk of 60 TiB, used up to its last block, and
# one with sectors of 4 KiB that takes 32 KiB per command. rawio checks the data
# in this boot and in the next one, main() where it lies on the disks.
import os
from pathlib import Path
import subprocess as sp
import sys
import tempfile
import time

from guest import Guest, clean, finish, root

HUGE = 60 << 20  # MiB
ESP = 65         # MiB before the root


def nvme(path, name, form, options='', namespace=''):
    return ['-drive', f'file={path},if=none,format={form},id={name},discard=unmap',
            '-device', f'nvme,serial=vol-{name},id=c-{name}{options}',
            '-device', f'nvme-ns,drive={name},bus=c-{name},nsid=1{namespace}']


def pattern(mib):
    """The first bytes that rawio writes there."""
    return ((mib << 20) * 0x9e3779b97f4a7c15 % (1 << 64)).to_bytes(8, 'little')


def guest(board, tmp):
    return Guest(*nvme(tmp / 'boot.img', 'boot', 'raw', ',bootindex=0'), *nvme(tmp / 'huge.img', 'huge', 'qcow2'),
                 *nvme(tmp / 'wide.img', 'wide', 'raw', ',mdts=3', ',logical_block_size=4096,physical_block_size=4096'),
                 board=board, kernel=None)


# Device, MiB and the offset of the first one.
RANGES = [('/dev/nvme1n1', 40, 0), ('/dev/nvme1n1', 40, HUGE - 40), ('/dev/nvme1n1', 8, (16 << 20) - 4),
          ('/dev/nvme2n1', 100, 900), ('/data', 100, 0)]


def main():
    start = time.monotonic()
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        image = root(tmp / 'root.img', 'build/aws/rawio')
        sp.run(['scripts/mkusb.sh', tmp / 'boot.img', image, 'build/kernel.efi'], check=True,
               env=dict(os.environ, ANYWHERE='1', ARGS='loglevel=7'))
        sp.run(['qemu-img', 'create', '-q', '-f', 'qcow2', tmp / 'huge.img', f'{HUGE}M'], check=True)
        with (tmp / 'wide.img').open('wb') as f:
            f.truncate(1000 << 20)
        uuid = sp.check_output(['sfdisk', '--part-uuid', tmp / 'boot.img', '2'], text=True).strip().lower()
        with guest('q35', tmp) as g:
            boot = g.read()
            assert f'nvme1n1: QEMU NVMe Ctrl vol-huge size={HUGE << 20} bytes' in boot, boot
            assert '[ext4] root=/dev/nvme0n1p2 rw' in boot, boot
            assert f'root=partuuid={uuid}' in g.command('cat /proc/cmdline').lower()
            assert f'partuuid={uuid}' in g.command('cat /sys/class/block/nvme0n1p2/uevent').lower()
            assert 'wrong data' in g.command('rawio /dev/nvme2n1 1 5 check')  # nobody wrote there
            for where in RANGES:
                assert 'rawio ok' in g.command('rawio %s %d %d' % where), where
            g.command('for i in 1 2 3 4; do rawio /part$i 30 0 >/out$i & done; wait; sync')
            assert g.command('cat /out?').count('rawio ok') == 4
            g.off()
        with guest('pc', tmp) as g:
            assert '[ext4] root=/dev/nvme0n1p2 rw' in g.read()
            for where in RANGES:
                assert 'rawio ok' in g.command('rawio %s %d %d check' % where), where
            for i in range(1, 5):
                assert 'rawio ok' in g.command(f'rawio /part{i} 30 0 check')
            g.off()
        for device, count, first in RANGES[:4]:
            name, form = ('huge.img', 'qcow2') if '1n1' in device else ('wide.img', 'raw')
            for mib in (first, first + count - 1):
                dump = sp.check_output(['qemu-io', '-r', '-f', form, '-c', f'read -v {mib << 20} 512', tmp / name], text=True)
                assert dump.splitlines()[0].startswith(f'{mib << 20:08x}:  {pattern(mib).hex(" ")} '), f'{device} MiB {mib}: {dump}'
        sp.run(['dd', f'if={tmp / "boot.img"}', f'of={image}', 'bs=1M', f'skip={ESP}',
                f'count={image.stat().st_size >> 20}', 'conv=sparse', 'status=none'], check=True)
        clean(image)
    finish('aws_nvme', start)


if __name__ == '__main__':
    sys.exit(main())
