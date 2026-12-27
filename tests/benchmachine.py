# What the benchmarks need to know about the machine: QEMU arguments, names of
# Alpine's packages and where the kernels lie. ARCH is x86_64 (KVM) or arm64
# (TCG). pin keeps the vCPUs of a guest on cores of their own.
import json
import os
from pathlib import Path
import platform
import socket

ARCH = {'aarch64': 'arm64'}.get(os.environ.get('ARCH', platform.machine()), os.environ.get('ARCH', platform.machine()))
X86 = ARCH == 'x86_64'
APK = 'x86_64' if X86 else 'aarch64' # Alpine's name
IMAGE = 'build/kernel.efi' if X86 else 'build/kernel.elf'
CONSOLE = 'ttyS0' if X86 else 'ttyAMA0'
MEMORY = os.environ.get('MEMORY', '4G' if X86 else '1G')
FIRMWARE = [Path(p) for p in ('/usr/share/OVMF/OVMF_CODE_4M.fd', '/usr/share/edk2/x64/OVMF_CODE.4m.fd',
                              '/usr/share/OVMF/OVMF_CODE.fd')]


def qemu(cpus, disk, qmp):
    if X86:
        code = next(p for p in FIRMWARE if p.exists())
        variables = code.with_name(code.name.replace('CODE', 'VARS'))
        args = ['qemu-system-x86_64', '-machine', 'q35,accel=kvm', '-cpu', 'host', '-vga', 'none',
                '-drive', f'if=pflash,format=raw,readonly=on,file={code}',
                '-drive', f'if=pflash,format=raw,snapshot=on,file={variables}']
        bus = 'pci'
    else:
        args = ['qemu-system-aarch64', '-M', 'virt,gic-version=2', '-cpu', 'cortex-a72',
                '-global', 'virtio-mmio.force-legacy=false']
        bus = 'device'
    return [*args, '-smp', str(cpus), '-m', MEMORY, '-device', f'virtio-rng-{bus}', '-display', 'none',
            '-serial', 'stdio', '-netdev', 'user,id=n0', '-device', f'virtio-net-{bus},netdev=n0',
            '-drive', f'file={disk},if=none,format=raw,id=d0', '-device', f'virtio-blk-{bus},drive=d0',
            '-qmp', f'unix:{qmp},server=on,wait=off']


# The symbols of an EFI image are in the ELF file next to it.
def symbols(kernel):
    return str(Path(kernel).with_suffix('.elf'))


# One host CPU per physical core, those of the lowest siblings first.
def host_cpus():
    first, second = [], []
    for cpu in sorted(os.sched_getaffinity(0)):
        text = Path(f'/sys/devices/system/cpu/cpu{cpu}/topology/thread_siblings_list').read_text()
        lowest = int(text.replace('-', ',').split(',')[0])
        (first if cpu == lowest else second).append(cpu)
    return first + second


class Monitor:
    def __init__(self, path):
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.connect(path)
        self.file = self.sock.makefile('rw')
        self.file.readline()
        self.call('qmp_capabilities')

    def call(self, name, **arguments):
        self.file.write(json.dumps({'execute': name, 'arguments': arguments}) + '\n')
        self.file.flush()
        while True:
            reply = json.loads(self.file.readline())
            if 'return' in reply:
                return reply['return']

    def close(self):
        self.file.close()
        self.sock.close()


# Under KVM two vCPUs on one core slow each other down, by chance of the host's
# scheduler. TCG guests stay where they are. PIN=0 turns this off.
def pin(qmp):
    if not X86 or os.environ.get('PIN') == '0':
        return
    monitor = Monitor(qmp)
    cpus = host_cpus()
    for i, cpu in enumerate(monitor.call('query-cpus-fast')):
        os.sched_setaffinity(cpu['thread-id'], {cpus[i % len(cpus)]})
    monitor.close()
