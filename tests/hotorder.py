#!/usr/bin/env python3
"""make hot-order: write arch/arm64/hot.order, the functions of busy paths.

The linker puts them next to each other, first those that start programs, then
those of other common system calls. Boots build/kernel.elf with tests/bench/hotpath.c
as init and counts the blocks QEMU executes. The difference between two
numbers of repetitions leaves out the boot.
"""
import bisect
import collections
import os
import re
import subprocess as sp
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

WORK, KERNEL = Path('build/hotorder').resolve(), 'build/kernel.elf'
FEW, MANY = 4, 14
QEMU = ['qemu-system-aarch64', '-M', 'virt,gic-version=2', '-cpu', 'cortex-a72', '-smp', '1', '-m', '1G',
        '-display', 'none', '-serial', f'file:{os.devnull}', '-monitor', 'none', '-nic', 'none',
        '-global', 'virtio-mmio.force-legacy=false', '-device', 'virtio-rng-device', '-kernel', KERNEL,
        '-d', 'exec,nochain', '-D', '/dev/stdout', '-device', 'virtio-blk-device,drive=d0']


def disk():
    root = WORK / 'root'
    sp.run(['rm', '-rf', WORK], check=True)
    for d in ('bin', 'sbin', 'tmp', 'proc', 'dev', 'sys', 'run', 'mnt', 'etc', 'w'):
        (root / d).mkdir(parents=True)
    sp.run(['cp', 'build/busybox/busybox', root / 'bin'], check=True)
    sp.run(['cp', 'build/bench/hotpath', root / 'sbin/init'], check=True)
    sp.run(['scripts/mkimg.sh', WORK / 'disk.img'], check=True, stdout=sp.DEVNULL, stderr=sp.DEVNULL,
           env={**os.environ, 'ROOT_TREE': str(root), 'IMG_SIZE': '256M'})


def blocks(job):
    part, count = job
    image = WORK / f'{part}-{count}.img'
    sp.run(['cp', '--sparse=always', WORK / 'disk.img', image], check=True)
    guest = sp.Popen(['timeout', '120', *QEMU, '-append', f'root=/dev/vda part={part} count={count}',
                      '-drive', f'file={image},if=none,format=raw,id=d0'], stdin=sp.DEVNULL, stdout=sp.PIPE)
    # Trace 0: 0x7f... [cs_base/pc/flags/cflags] symbol
    found = collections.Counter(line.split(b'/', 2)[1] for line in guest.stdout if line.startswith(b'Trace '))
    if guest.wait():
        sys.exit('hotorder: the guest did not finish')
    return {int(pc, 16): n for pc, n in found.items() if pc.startswith(b'ffffff80')}


def main():
    disk()
    table = []
    for line in sp.check_output(['nm', '-n', KERNEL], text=True).splitlines():
        m = re.fullmatch(r'(\w+) [tT] ([^$]\S*)', line)
        if m:
            table.append((int(m[1], 16), m[2]))
    starts = [a for a, _ in table]
    jobs = [(part, count) for part in (0, 1) for count in (FEW, MANY)]
    with ThreadPoolExecutor(4) as pool:
        runs = dict(zip(jobs, pool.map(blocks, jobs)))
    order = []
    for part in (0, 1):
        calls = collections.Counter()
        for pc, n in runs[part, MANY].items():
            calls[table[bisect.bisect_right(starts, pc) - 1][1]] += n - runs[part, FEW].get(pc, 0)
        order += [f for f, n in calls.most_common() if n >= .9 * (MANY - FEW) and f not in order]
    Path('arch/arm64/hot.order').write_text('\n'.join(order) + '\n')
    sp.run(['rm', '-rf', WORK], check=True)
    print(f'hotorder: {len(order)} functions')


if __name__ == '__main__':
    main()
