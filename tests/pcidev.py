# Boot the console kernel with all virtio devices and a USB disk on PCI, on both
# interrupt controllers, with MSI-X and with shared INTx lines, once behind a
# root port. Each guest copies data between its disks and pings the gateway.
import hashlib
import machine
import os
from pathlib import Path
import random
import subprocess
import sys
import tempfile
import time


def guest(gic, vectors, port, tmp, log):
    data = random.Random(gic * 2 + bool(vectors)).randbytes(8 << 20)
    disk, stick = tmp / 'disk.img', tmp / 'stick.img'
    disk.write_bytes(data + bytes(8 << 20))
    stick.write_bytes(bytes(16 << 20))
    tail = vectors + (',bus=rp' if port else '')
    command = ['qemu-system-aarch64', '-M', f'virt,gic-version={gic}', '-cpu', 'cortex-a72', '-smp', '2', '-m', '1G',
               '-display', 'none', '-monitor', 'none', '-serial', 'stdio', '-no-reboot', '-kernel', 'build/kernel.elf',
               '-device', 'virtio-rng-pci', '-device', 'virtio-gpu-pci' + vectors, '-device', 'virtio-keyboard-pci' + vectors]
    if port:
        command += ['-device', 'pcie-root-port,id=rp,chassis=1']
    command += ['-drive', f'file={disk},if=none,format=raw,id=d0', '-device', 'virtio-blk-pci,drive=d0' + tail,
                '-netdev', 'user,id=n0', '-device', 'virtio-net-pci,netdev=n0' + vectors,
                '-drive', f'file={stick},if=none,format=raw,id=d1', '-device',
                'nec-usb-xhci,msi=off,msix=off' if vectors else 'qemu-xhci', '-device', 'usb-storage,drive=d1']
    script = ('dd if=/dev/vda of=/dev/vda bs=1M count=8 seek=8; dd if=/dev/vda of=/dev/sda bs=1M; sync;'
              'ping -c 3 -w 10 10.0.2.2 | grep received; ls /dev/dri /dev/input; dmesg | grep irq=; poweroff -f\n')
    with subprocess.Popen(machine.command(command), stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as proc:
        os.set_blocking(proc.stdout.fileno(), False)
        out, sent, end = b'', False, time.monotonic() + 60
        while proc.poll() is None and time.monotonic() < end:
            out += proc.stdout.read() or b''
            if not sent and b'# ' in out and b'Azura' in out:
                proc.stdin.write(script.encode())
                proc.stdin.flush()
                sent = True
            time.sleep(.05)
        late = proc.poll() is None
        if late:
            proc.kill()
        out += proc.stdout.read() or b''
    log.write(out)
    wanted = hashlib.md5(data + data).digest()
    if late:
        return 'timeout'
    if proc.returncode:
        return 'QEMU did not start'
    for path in (disk, stick):
        if hashlib.md5(path.read_bytes()).digest() != wanted:
            return f'contents of {path.name}'
    if machine.X86:
        return pc(out, vectors)
    for text in (b'3 packets received', b'card0', b'event0', b'GICv%d ' % gic):
        if text not in out:
            return f'missing {text.decode()}'
    # SPIs of INTx lines are 35 to 38, GICv2m has 80 and up, LPIs start at 8192.
    line = next(l for l in out.splitlines() if l.startswith(b'gpu: virtio'))
    irq = int(line.rsplit(b'irq=', 1)[1])
    if not (35 <= irq <= 38 if vectors else irq >= (8192 if gic == 3 else 80)):
        return f'interrupt {irq}'
    return None


# The same on the PC, where lines have vectors 56 to 59 and messages 64 and up.
def pc(out, vectors):
    for text in (b'3 packets received', b'card0', b'event0', b'APIC timer'):
        if text not in out:
            return f'missing {text.decode()}'
    line = next(l for l in out.splitlines() if l.startswith(b'gpu: virtio'))
    irq = int(line.rsplit(b'irq=', 1)[1])
    if not (56 <= irq < 60 if vectors else 64 <= irq < 240):
        return f'interrupt {irq}'
    return None


def main():
    logs = Path('build/test-logs')
    logs.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory() as tmp, (logs / 'pci_devices.log').open('wb') as log:
        for gic, vectors, port in [(2, '', False), (2, ',vectors=0', False), (3, '', True), (3, ',vectors=0', True)]:
            reason = guest(gic, vectors, port, Path(tmp), log)
            if reason:
                print(f'GICv{gic}{vectors}: {reason}')
                return 1
    print('PASS pci_devices')
    return 0


if __name__ == '__main__':
    sys.exit(main())
