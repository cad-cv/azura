# The loader where the firmware makes it hard: build/aws/loader.efi is a kernel
# whose loader finds its place taken and switches to five page table levels if
# the CPU has them. TCG has CPUs with and without, KVM the one of this machine.
from pathlib import Path
import sys
import tempfile
import time

from guest import Guest, disk, finish, root


def main():
    start = time.monotonic()
    with tempfile.TemporaryDirectory() as tmp:
        image = root(Path(tmp) / 'root.img')
        for accel, cpu in (('tcg', 'max,la57=on,enforce'), ('tcg', 'max,la57=off'), ('kvm', 'host')):
            with Guest(*disk(image), '-no-reboot', kernel='build/aws/loader.efi', accel=accel, cpu=cpu) as g:
                assert 'ext4 root rw' in g.read(), f'{accel} {cpu}'
                assert 'root=/dev/vda' in g.command('cat /proc/cmdline')
                g.off()
    finish('aws_loader', start)


if __name__ == '__main__':
    sys.exit(main())
