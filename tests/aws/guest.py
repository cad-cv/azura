# What the tests of the hardware in cloud instances share: Guest is the console
# of a PC with firmware, root() makes its disk, finish() checks and reports.
import os
from pathlib import Path
import subprocess as sp
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import machine  # noqa: E402
from power import Console, clean  # noqa: E402,F401

LINE = 'loglevel=7 root=/dev/vda'


def root(path, *programs):
    """The disk of the console image, with more programs in /bin."""
    tree = path.with_suffix('.tree')
    (tree / 'bin').mkdir(parents=True)
    for program in programs:
        sp.run(['cp', program, tree / 'bin'], check=True)
    sp.run(['scripts/mkimg.sh', path, 'build/console.cpio'], check=True, env=dict(os.environ, ROOT_TREE=str(tree)))
    return path


def disk(path, name='d0'):
    """A virtio disk that forgets what the guest wrote."""
    return ['-drive', f'file={path},if=none,format=raw,id={name},snapshot=on', '-device', f'virtio-blk-pci,drive={name}']


class Guest(Console):
    """Runs until the end of a with block. All devices come from extra. Without
    a kernel the firmware looks for one, memory None leaves that to extra."""

    def __init__(self, *extra, board='q35', cpus=2, memory='1G', kernel='build/kernel.efi', line=LINE, accel='kvm', cpu='host',
                 patience=60):
        self.patience = patience
        self.proc = sp.Popen([
            machine.QEMU, '-M', f'{board},accel={accel}', '-cpu', cpu, '-smp', str(cpus), *(['-m', memory] if memory else []),
            '-nic', 'none', '-vga', 'none', *machine.firmware(), '-display', 'none', '-serial', 'stdio', '-monitor', 'none',
            *(['-kernel', kernel, '-append', line] if kernel else []), *machine.AWAKE, *extra],
            stdin=sp.PIPE, stdout=sp.PIPE, stderr=sp.STDOUT)
        self.pending = ''

    def read(self, marker='# '):
        # Console.read waits 15 s. A guest that is large, emulated or next to
        # others on a busy host may take longer between two pieces of output.
        end = time.monotonic() + self.patience
        while True:
            try:
                return super().read(marker)
            except AssertionError as error:
                if self.proc.poll() is not None or time.monotonic() > end or 'KERNEL PANIC' in str(error):
                    raise

    def off(self):
        """Switch the guest off and expect that QEMU ends."""
        out = self.command('exec poweroff -f', None)
        assert 'ACPI SYSTEM_OFF' in out, out
        return out


def finish(name, start):
    print(f'{name} took {time.monotonic() - start:.1f} s')
    print('PASS', name)
