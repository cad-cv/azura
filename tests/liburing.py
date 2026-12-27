#!/usr/bin/env python3
"""Run the test suite of liburing in a guest: python3 -B tests/liburing.py [TEST...]

Downloads and builds a pinned release with the host compiler (arm64 only),
puts the static tests on an ext4 disk and boots build/kernel.elf from it. A
guest that hangs is started again after the test in question. Expected results
are in tests/liburing.txt, only differences from it make the run fail. JOBS
guests with a disk each share the tests.
"""
import hashlib
import os
import re
import selectors
import subprocess
import sys
import tarfile
import time
import urllib.request
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

VERSION = '2.8'
SHA256 = '3ed7891d1b2bbe743ef3fb6d0a4970e630aa02d7c7bd3b0212791fb7be815984'
URL = f'https://github.com/axboe/liburing/archive/refs/tags/liburing-{VERSION}.tar.gz'
WORK = Path('build/liburing').resolve()
JOBS = int(os.environ.get('JOBS', max(1, (os.cpu_count() or 1) // 2)))  # guests at once
LIMIT = int(os.environ.get('LIMIT', 40))  # seconds per test in the guest

def build():
    source = WORK / f'liburing-liburing-{VERSION}'
    tests = source / 'test'
    if (WORK / '.built').exists():
        return tests
    WORK.mkdir(parents=True, exist_ok=True)
    data = urllib.request.urlopen(URL, timeout=60).read()
    if hashlib.sha256(data).hexdigest() != SHA256:
        sys.exit('liburing: wrong checksum')
    archive = WORK / 'liburing.tar.gz'
    archive.write_bytes(data)
    with tarfile.open(archive) as tar:
        tar.extractall(WORK, filter='data')
    log = open(WORK / 'build.log', 'w')
    env = {**os.environ, 'LDFLAGS': '-static'}
    subprocess.run(['./configure'], cwd=source, check=True, stdout=log, stderr=log, env=env)
    subprocess.run(['make', '-sj4', '-C', 'src'], cwd=source, check=True, stdout=log, stderr=log)
    # Tests that need dynamic or special linking may fail to build.
    subprocess.run(['make', '-skj4', '-C', 'test', 'LDFLAGS=-static -L../src/'], cwd=source, stdout=log, stderr=log)
    (WORK / '.built').touch()
    return tests


def disk(tests, names, part):
    root = part / 'root'
    part.mkdir(exist_ok=True)
    subprocess.run(['rm', '-rf', root], check=True)
    for d in ('t', 'bin', 'sbin', 'tmp', 'proc', 'dev', 'sys', 'run', 'mnt', 'etc'):
        (root / d).mkdir(parents=True)
    for name in names:
        subprocess.run(['strip', '-o', root / 't' / name, tests / f'{name}.t'], check=True)
    (root / 'list').write_text('\n'.join(names) + '\n')
    subprocess.run(['cc', '-static', '-O2', '-Wall', '-Werror', f'-DLIMIT={LIMIT}', 'tests/liburing_init.c',
                    '-o', root / 'sbin/init'], check=True)
    env = {**os.environ, 'ROOT_TREE': str(root), 'IMG_SIZE': '1G'}
    subprocess.run(['scripts/mkimg.sh', str(part / 'disk.img')], check=True, env=env)


def boot(start, log, image):
    """Returns results, the test that was running at the end, and whether all are done."""
    cpus = os.environ.get('CPUS', '4')
    command = ['qemu-system-aarch64', '-M', 'virt,gic-version=2', '-cpu', 'cortex-a72', '-smp', cpus, '-m', '2G',
               '-nographic', '-global', 'virtio-mmio.force-legacy=false', '-device', 'virtio-rng-device',
               '-kernel', 'build/kernel.elf', '-append', f'root=/dev/vda net=dual from={start}',
               '-netdev', 'user,id=n0', '-device', 'virtio-net-device,netdev=n0',
               '-drive', f'file={image},if=none,format=raw,id=d0', '-device', 'virtio-blk-device,drive=d0']
    guest = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    poll = selectors.DefaultSelector()
    poll.register(guest.stdout, selectors.EVENT_READ)
    results, current, done, pending = {}, None, False, b''
    limit = time.monotonic() + 60
    while time.monotonic() < limit:
        if not poll.select(1):
            continue
        data = os.read(guest.stdout.fileno(), 65536)
        if not data:
            break
        log.write(data)
        *lines, pending = (pending + data).split(b'\n')
        for line in lines:
            m = re.search(rb'@@ (start|end|done) ?(\S*) ?(\d*)', line)
            if not m:
                continue
            limit = time.monotonic() + LIMIT + 30
            if m[1] == b'done':
                done = True
            elif m[1] == b'start':
                current = m[2].decode()
            else:
                results[m[2].decode()] = int(m[3])
                current = None
    guest.kill()
    guest.wait()
    return results, current, done


def share(tests, names, part):
    """Runs some of the tests in a guest of their own."""
    disk(tests, names, part)
    results, start = {}, names[0]
    with open(part / 'run.log', 'wb', buffering=0) as log:
        while start:
            found, current, done = boot(start, log, part / 'disk.img')
            results |= found
            if current:
                results[current] = -1
            left = [n for n in names if n not in results]
            start = left[0] if left and not done and (found or current) else None
    return results


def main():
    tests = build()
    wanted = sys.argv[1:]
    names = sorted(p.stem for p in tests.glob('*.t') if not wanted or p.stem in wanted)
    jobs = min(JOBS, len(names))
    results = {}
    with ThreadPoolExecutor(jobs) as pool:
        for found in pool.map(lambda i: share(tests, names[i::jobs], WORK / f'part{i}'), range(jobs)):
            results |= found
    expected = dict(line.split(maxsplit=1) for line in Path('tests/liburing.txt').read_text().splitlines()
                    if line and line[0] != '#') if Path('tests/liburing.txt').exists() else {}
    words = {0: 'pass', 77: 'skip', 137: 'timeout', -1: 'hang'}
    bad, count = 0, {}
    for name in names:
        word = words.get(results.get(name, -1), 'fail')
        count[word] = count.get(word, 0) + 1
        known = expected.get(name, 'pass').split()[0]
        if word != known and not (word == 'pass' and known == 'skip'):
            bad += 1
            print(f'{word.upper()} {name} ({known} expected)')
    print('liburing', VERSION, ' '.join(f'{k}={v}' for k, v in sorted(count.items())), f'unexpected={bad}')
    sys.exit(bool(bad))


if __name__ == '__main__':
    main()
