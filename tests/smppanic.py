# Send every CPU of an idle guest into panic() at once through the QEMU gdb
# stub. Exactly one intact report may appear. make test-smp-panic runs this.
import machine
import os
from pathlib import Path
import re
import socket
import subprocess
import sys
import tempfile
import time

KERNEL = sys.argv[1] if len(sys.argv) > 1 else 'build/kernel.elf'
CPUS = 8
PC, ARGUMENT = ('10', '5') if machine.X86 else ('20', '0')  # register numbers of the stub
LOG = Path('build/test-logs/smppanic.log')


class Stub:
    def __init__(self, path):
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.settimeout(10)
        self.sock.connect(path)

    def send(self, text):
        self.sock.sendall(b'$%s#%02x' % (text.encode(), sum(text.encode()) & 255))

    def reply(self):
        data = b''
        while not re.search(rb'\$[^#]*#..', data):
            data += self.sock.recv(4096)
        self.sock.sendall(b'+')
        return re.search(rb'\$([^#]*)#', data)[1].decode()

    def call(self, text):
        self.send(text)
        return self.reply()


def symbol(name):
    table = subprocess.run(['llvm-nm', KERNEL], capture_output=True, text=True, check=True).stdout
    return int(re.search(rf'^([0-9a-f]+) \w {name}$', table, re.M)[1], 16)


def little(value):
    return value.to_bytes(8, 'little').hex()


def main():
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory() as tmp, LOG.open('wb') as out:
        path = os.path.join(tmp, 'gdb')
        qemu = subprocess.Popen(
            machine.command(['qemu-system-aarch64', '-M', 'virt,gic-version=2', '-cpu', 'cortex-a72', '-nic', 'none',
             '-smp', str(CPUS), '-m', '1G', '-global', 'virtio-mmio.force-legacy=false',
             '-device', 'virtio-rng-device', '-display', 'none', '-monitor', 'none',
             '-serial', 'stdio', '-kernel', KERNEL,
             '-chardev', f'socket,path={path},server=on,wait=off,id=g', '-gdb', 'chardev:g']),
            stdin=subprocess.PIPE, stdout=out, stderr=subprocess.STDOUT)
        try:
            end = time.monotonic() + 30
            while not LOG.read_bytes().endswith(b'# '):
                if time.monotonic() > end or qemu.poll() is not None:
                    raise ValueError('no shell prompt')
                time.sleep(.1)
            time.sleep(.5)
            stub = Stub(path) # connecting stops the guest
            stub.call('?')
            for _ in range(50):
                # An idle CPU waits in the kernel with a valid EL1 stack.
                counters = []
                for cpu in range(1, CPUS + 1):
                    stub.call(f'Hg{cpu:x}')
                    if machine.X86:
                        stub.call('g') # single registers of a KVM guest are stale before
                    counters.append(int.from_bytes(bytes.fromhex(stub.call('p' + PC)), 'little'))
                if all(pc >> 63 for pc in counters):
                    break
                stub.send('c')
                time.sleep(.05)
                stub.sock.sendall(b'\x03')
                stub.reply()
            else:
                raise ValueError('CPUs never idle')
            entry, reason = symbol('panic'), symbol('zero_page')
            for cpu in range(1, CPUS + 1):
                if [stub.call(f'Hg{cpu:x}'), stub.call(f'P{ARGUMENT}={little(reason)}'),
                        stub.call(f'P{PC}={little(entry)}')] != ['OK'] * 3:
                    raise ValueError('cannot set registers')
            start = len(LOG.read_bytes())
            stub.send('c')
            qemu.wait(20) # the reporting CPU powers the guest off
        finally:
            if qemu.poll() is None:
                qemu.kill()
            qemu.wait()
    report = LOG.read_bytes()[start:].decode(errors='replace').replace('\r', '')
    value = '0x[0-9a-f]{16}'
    regs = ''.join(f'x{i:02}={value}' + ('\n' if i % 2 else ' ') for i in range(31))
    shape = (rf'\nKERNEL PANIC: \n{regs}sp={value}\nESR_EL1={value} EC={value} ISS={value}[^\n]*\n'
             rf'FAR_EL1={value} ELR_EL1={value}\nBacktrace:( {value})+\n')
    if not re.fullmatch(shape, report):
        raise ValueError(f'damaged report:\n{report[:1500]}')


try:
    main()
except (ValueError, OSError, subprocess.SubprocessError) as error:
    print('FAIL smppanic', error)
    sys.exit(1)
print('PASS smppanic')
