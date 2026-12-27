# PCI trees as firmware leaves them, on q35 and on the older PC without memory
# mapped configuration: a network card and a USB disk behind bridges have to
# work, there also behind a second host bridge. Then a reset and the power button.
import hashlib
import json
from pathlib import Path
import random
import socket
import sys
import tempfile
import time

from guest import Guest, disk, finish, root

TREES = {
    'q35': ['-device', 'pcie-root-port,id=rp1,chassis=1', '-device', 'x3130-upstream,id=up,bus=rp1',
            '-device', 'xio3130-downstream,id=down,bus=up,chassis=2', '-device', 'virtio-net-pci,netdev=n0,bus=down',
            '-device', 'pxb-pcie,id=far,bus_nr=0x24,bus=pcie.0', '-device', 'pcie-root-port,id=rp2,bus=far,chassis=3',
            '-device', 'qemu-xhci,bus=rp2'],
    'pc': ['-device', 'pci-bridge,id=bridge,chassis_nr=1', '-device', 'virtio-net-pci,netdev=n0,bus=bridge,addr=1',
           '-device', 'qemu-xhci,bus=bridge,addr=2'],
}
# The devices behind bridges, by the numbers that the kernel logs in hex.
FOUND = {'q35': ['pci 3:0.0 1af4:1041', 'pci 24:0.0 1b36:c', 'pci 25:0.0 1b36:d'],
         'pc': ['pci 1:1.0 1af4:1000', 'pci 1:2.0 1b36:d']}


def press(path):
    """The power button, by the monitor of QEMU."""
    with socket.socket(socket.AF_UNIX) as s:
        s.connect(path)
        with s.makefile('rw') as f:
            for command in ('qmp_capabilities', 'system_powerdown'):
                f.readline()
                f.write(json.dumps({'execute': command}) + '\n')
                f.flush()
            f.readline()


def board(name, tmp, image):
    data = random.Random(name).randbytes(4 << 20)
    stick, monitor = tmp / 'stick.img', tmp / 'qmp'
    stick.write_bytes(data)
    monitor.unlink(missing_ok=True)
    with Guest(*disk(image), *TREES[name], '-netdev', 'user,id=n0', '-drive', f'file={stick},if=none,format=raw,id=u0',
               '-device', 'usb-storage,drive=u0', '-qmp', f'unix:{monitor},server=on,wait=off', board=name) as g:
        for again in range(2):
            boot = g.read()
            for text in FOUND[name]:
                assert text in boot, f'{name}: no {text}'
            assert hashlib.md5(data).hexdigest() in g.command('md5sum /dev/sda'), f'{name}: USB disk'
            assert '3 packets received' in g.command('ping -c 3 -i .2 -w 10 10.0.2.2'), f'{name}: network'
            if not again:
                assert 'ACPI SYSTEM_RESET' in g.command('exec reboot -f', 'SYSTEM_RESET') + 'SYSTEM_RESET'
        press(str(monitor))
        start = time.monotonic()
        out = g.read(None)
        assert 'power button' in out and 'ext4 remount ro' in out and 'ACPI SYSTEM_OFF' in out, out
        assert time.monotonic() - start < 30


def main():
    start = time.monotonic()
    with tempfile.TemporaryDirectory() as tmp:
        image = root(Path(tmp) / 'root.img')
        for name in TREES:
            board(name, Path(tmp), image)
    finish('aws_pci', start)


if __name__ == '__main__':
    sys.exit(main())
