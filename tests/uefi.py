# Boot the disk of scripts/mkusb.sh as UEFI firmware does, without -kernel. The
# loader has to find its command line and the kernel its root on the USB disk.
import machine
import os
from pathlib import Path
import subprocess as sp
import sys
import tempfile

from power import Console, clean

ESP = 65 << 20  # where the root begins


class Stick(Console):
    """The console of a guest that has nothing but the stick."""

    def __init__(self, stick):
        self.proc = sp.Popen([
            machine.QEMU, '-M', 'q35,accel=kvm', '-cpu', 'host', '-m', '1G', '-nic', 'none', '-vga', 'none',
            *machine.firmware(), '-display', 'none', '-serial', 'stdio',
            '-drive', f'file={stick},if=none,format=raw,id=usb', *machine.AWAKE, '-device', 'qemu-xhci',
            '-device', 'usb-storage,drive=usb,bootindex=0'],
            stdin=sp.PIPE, stdout=sp.PIPE, stderr=sp.STDOUT)
        self.pending = ''


def main():
    with tempfile.TemporaryDirectory() as tmp:
        root, stick = Path(tmp) / 'root.img', Path(tmp) / 'stick.img'
        sp.run(['scripts/mkimg.sh', root, 'build/console.cpio'], check=True)
        sp.run(['scripts/mkusb.sh', stick, root, 'build/kernel.efi'], check=True, env=dict(os.environ, ARGS='loglevel=7'))
        with Stick(stick) as q:
            boot = q.read()
            assert '[init] checking /dev/sda2' in boot and '[ext4] root=/dev/sda2 rw' in boot, boot
            assert 'root=/dev/sda2 loglevel=7' in q.command('cat /proc/cmdline')
            assert 'x86_64' in q.command('uname -m')
            q.command('echo persistent >/proof')
            assert 'ACPI SYSTEM_OFF' in q.command('exec poweroff -f', None)
        with Stick(stick) as q:  # firmware and tables are as before
            q.read()
            assert '\npersistent\n' in q.command('cat /proof')
            q.command('exec poweroff -f', None)
        sp.run(['dd', f'if={stick}', f'of={root}', 'bs=1M', f'skip={ESP >> 20}', f'count={root.stat().st_size >> 20}',
                'conv=sparse', 'status=none'], check=True)
        clean(root)
    print('PASS uefi_boot')


if __name__ == '__main__':
    sys.exit(main())
