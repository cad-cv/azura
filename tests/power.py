# Drive the production console over a private ext4 image. Check real PSCI
# resets in one QEMU process and inspect the offline disk after each off.
import machine
import os
from pathlib import Path
import re
import select
import subprocess as sp
import tempfile
import time


class Console:
    def __init__(self, image, args='', config=None, drive='', extra=()):
        path = f'blkdebug:{config}:{image}' if config else image
        self.proc = sp.Popen(machine.command([
            'qemu-system-aarch64', '-M', 'virt,gic-version=2', '-cpu', 'cortex-a72', '-nic', 'none',
            '-m', '1G', '-global', 'virtio-mmio.force-legacy=false',
            '-device', 'virtio-rng-device', '-display', 'none', '-serial', 'stdio',
            '-kernel', 'build/kernel.elf', '-append', 'root=/dev/vda ' + args,
            '-drive', f'file={path},if=none,format=raw,id=d0{drive}',
            '-device', 'virtio-blk-device,drive=d0', *extra]),
            stdin=sp.PIPE, stdout=sp.PIPE, stderr=sp.STDOUT)
        self.pending = ''

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.proc.kill()
        self.proc.wait()

    def read(self, marker='# '):
        end = time.monotonic() + 15
        while not marker or marker not in self.pending:
            left = end - time.monotonic()
            assert left > 0 and select.select([self.proc.stdout], [], [], left)[0], (marker, self.pending)
            data = os.read(self.proc.stdout.fileno(), 8192)
            if not data:
                assert not marker and self.proc.wait(1) == 0
                break
            self.pending += data.decode(errors='replace').replace('\r', '')
        out, _, self.pending = self.pending.partition(marker) if marker else (self.pending, '', '')
        print(out, flush=True)
        assert 'KERNEL PANIC' not in out
        return out

    def command(self, cmd, marker='# '):
        self.proc.stdin.write((cmd + '\n').encode())
        self.proc.stdin.flush()
        return self.read(marker)


def clean(image):
    report = sp.check_output(['e2fsck', '-fn', image], stderr=sp.STDOUT,
                             text=True, env=dict(os.environ, LC_ALL='C'))
    print(report)
    assert 'not cleanly unmounted' not in report
    assert all(line.startswith(('e2fsck ', 'Pass ', f'{image}: ')) for line in report.splitlines())
    with image.open('rb') as disk:
        disk.seek(1024 + 58)
        assert disk.read(2) == b'\x01\x00'


def logs(image):
    with Console(image, 'loglevel=8 quiet') as q:
        assert 'CPU0' not in q.read()
        boot = q.command('dmesg -c')
        for part in ('Azura-0.1', 'built ', 'RAM 0x', 'free pages=', 'CPU0 arm64',
                     'GICv2 timer irq=30', 'virtio type=2 mmio=', 'virtio type=4 mmio=',
                     'vda size=', 'ext4 blocks=', 'features compat=', 'state=clean',
                     'ext4 root rw', 'block cache=', 'initramfs=', 'init=/init'):
            part = machine.expect(part)
            assert part in boot, part
        assert 'CPU0' not in q.command('dmesg')
        result = q.command('power-test')
        pid = re.search(r'probes passed child=(\d+)', result)[1]
        assert '[ENOSYS]' not in result
        log = q.command('dmesg -c')
        assert f'fatal pid={pid} comm=power-test signal=11 addr=0x1234 pc=0x' in log
        assert 1 <= log.count('[ENOSYS] nr=9999') <= 8
        assert '[ENOSYS]' not in q.command('dmesg')
        assert 'mount tmpfs' not in q.command('dmesg -n 3; mount -t tmpfs none /mnt')
        assert 'umount mnt' in q.command('dmesg -n 8; umount /mnt')
        assert 'mount tmpfs on mnt' in q.command('dmesg')
        q.command('exec halt', None)
    clean(image)


def cycles(image):
    with Console(image, 'loglevel=7') as q:
        assert 'root=/dev/vda rw' in q.read()
        q.command('echo persistent >/proof')
        q.command('power-test stop &', 'writer ready')
        out = q.command('poweroff -f', None)
        assert 'shutdown SIGKILL' in out and 'ext4 remount ro' in out
        elapsed = int(re.search(r'SYSTEM_OFF elapsed=(\d+)', out)[1])
        assert 1000000 <= elapsed < 2000000
    clean(image)
    with Console(image, 'loglevel=7') as q:
        boot = q.read()
        for i in range(21):
            assert 'state=clean' in boot and 'root=/dev/vda rw' in boot
            assert '\npersistent\n' in q.command('cat /proof')
            if i < 20:
                boot = q.command('exec reboot')
                if machine.X86:
                    assert 'ext4 remount ro' in boot and 'ACPI SYSTEM_RESET' in boot
                    continue
                assert 'ext4 remount ro' in boot and 'PSCI SYSTEM_RESET' in boot
        assert 'SYSTEM_OFF' in q.command('exec poweroff -f', None)
    clean(image)


def timeout(image):
    # Leave a sync task waiting on DMA with write throughput below the
    # final flush requirement. The timer must still end the synchronous wait.
    with Console(image, 'loglevel=7', drive=',throttling.iops-write=2') as q:
        q.read()
        out = q.command('dd if=/dev/zero of=/slow bs=4096 count=16; '
                        'sync & sleep 0.05; exec poweroff -nf', None)
        assert 'shutdown sync timeout' in out
        elapsed = int(re.search(r'SYSTEM_OFF elapsed=(\d+)', out)[1])
        assert 3000000 <= elapsed < 4500000
        assert 'ext4 remount ro' not in out


def failures(image):
    # Force one writeback failure on the existing data block, which a truncate
    # would replace. Bypass the
    # applet's optional preliminary sync so the kernel handles this error.
    block = sp.check_output(['debugfs', '-R', 'blocks /proof', image], text=True)
    cfg = image.with_suffix('.conf')
    cfg.write_text('[inject-error]\nevent = "write_aio"\nerrno = "5"\niotype = "write"\n'
                   f'sector = "{int(block) * 8}"\nonce = "on"\n')
    with Console(image, 'loglevel=7', cfg) as q:
        q.read()
        out = q.command('echo changed 1<>/proof; exec poweroff -nf', None)
        assert 'vda I/O error' in out and 'shutdown sync failed' in out
        assert 'SYSTEM_OFF' in out and 'ext4 remount ro' not in out
    with Console(image) as q:
        boot = q.read()
        assert 'recovering journal' in boot and 'root=/dev/vda rw' in boot
        q.command('exec halt', None)
    clean(image)


def main(tmp):
    image = Path(tmp) / 'root.img'
    tree = Path(tmp) / 'tree/bin'
    tree.mkdir(parents=True)
    (tree / 'power-test').write_bytes(Path('build/power-test').read_bytes())
    (tree / 'power-test').chmod(0o755)
    sp.run(['scripts/mkimg.sh', image, 'build/console.cpio'], check=True,
           env=dict(os.environ, ROOT_TREE=str(tree.parent)))
    logs(image)
    cycles(image)
    slow = Path(tmp) / 'slow.img'
    sp.run(['cp', '--sparse=always', image, slow], check=True)
    timeout(slow)
    failures(image)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as work:
        main(work)
    print('PASS power_cycles')
