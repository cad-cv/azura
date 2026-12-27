# The QEMU machine of an architecture. The runners describe their guests as the
# arm64 virt machine, command() turns that into the PC when the tests run for
# x86_64. ARCH comes from the Makefile and otherwise from the host.
import os
from pathlib import Path
import platform
import re
import subprocess as sp

ARCH = os.environ.get('ARCH') or {'aarch64': 'arm64'}.get(platform.machine(), platform.machine())
X86 = ARCH == 'x86_64'
MACHINE = 'x86_64' if X86 else 'aarch64'
QEMU = f'qemu-system-{MACHINE}'
IMAGE = 'efi' if X86 else 'elf'  # what -kernel starts
KERNEL_TEXT = 0xffff800002000000 if X86 else 0xffffff8040200000
MAP_BASE = 0xffffff0000000000 if X86 else 0xffffff8240000000
BREAK = 3 if X86 else 0x1234     # number in a breakpoint instruction
# What the arm64 kernel prints about its machine, and the PC in the same place.
EXPECT = (('0xffffff8240000000', f'{MAP_BASE:#x}'), ('0xffffff8040200000', f'{KERNEL_TEXT:#x}'),
          ('BRK immediate=0x0000000000001234', f'BRK immediate=0x{BREAK:016x}'),
          ('CPU0 arm64', 'CPU0 x86_64'), ('GICv2 timer irq=30', 'x2APIC timer irq=48'),
          ('virtio type=2 mmio=', ' 1af4:1001 class=10000 '), ('virtio type=4 mmio=', ' 1af4:1005 class=ff00 '))
LOADER = f'/lib/ld-musl-{MACHINE}.so.1'
FIRMWARE = ('/usr/share/OVMF/OVMF_CODE_4M.fd', '/usr/share/edk2/x64/OVMF_CODE.4m.fd', '/usr/share/OVMF/OVMF_CODE.fd')


def image(path):
    """The bootable form of a kernel that the Makefile links as path."""
    return re.sub(r'\.elf$', '.' + IMAGE, str(path))


def expect(text):
    """What to look for in the output instead of an arm64 text or list of them."""
    if not isinstance(text, str):
        return [expect(part) for part in text]
    for arm, pc in EXPECT if X86 else ():
        text = text.replace(arm, pc)
    return text


def firmware():
    code = os.environ.get('OVMF') or next((p for p in FIRMWARE if Path(p).exists()), FIRMWARE[0])
    return ['-drive', f'if=pflash,format=raw,readonly=on,file={code}',
            '-drive', f'if=pflash,format=raw,snapshot=on,file={code.replace("CODE", "VARS")}']


# UEFI polls virtio-gpu for the end of each command, and QEMU 10.2 may not work
# on one before its main loop gets some event. A guest without network or USB
# input has none, and one boot in four stood still in the firmware. Looking for
# a socket that is never there is an event every 50 ms. On a busy host the
# firmware also waits for a USB stick in steps of 5 s without it.
# QEMU before 9.2 (Ubuntu 24.04 has 8.2) only counts in seconds.
def awake():
    version = re.search(r'version (\d+)\.(\d+)', sp.run([QEMU, '--version'], stdout=sp.PIPE, text=True).stdout) if X86 else None
    old = version and (int(version[1]), int(version[2])) < (9, 2)
    return ['-chardev', 'socket,id=awake,path=/dev/null/awake,' + ('reconnect=1' if old else 'reconnect-ms=50')]


AWAKE = awake()


def command(args):
    """The same guest on this architecture, all virtio devices on PCI there."""
    if not X86:
        return args
    out, rest = [], iter(args)
    for arg in rest:
        if arg == 'qemu-system-aarch64':
            out += [QEMU, '-vga', 'none', *firmware()]
        elif arg == '-M':
            next(rest)
            out += ['-M', 'q35,accel=kvm']
        elif arg == '-cpu':
            next(rest)
            out += ['-cpu', 'host']
        elif arg == '-global' or arg == '-kernel':
            value = str(next(rest))
            if arg == '-kernel':
                out += [arg, image(value)]
            elif not value.startswith('virtio-mmio.'):
                out += [arg, value]
        elif arg == '-device':
            out += [arg, re.sub(r'^(virtio-[a-z]+)-device\b', r'\1-pci', next(rest))]
        else:
            out.append(arg)
    return out + (AWAKE if any(str(arg).startswith('virtio-gpu') for arg in out) else [])
