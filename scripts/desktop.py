#!/usr/bin/env python3
"""Turn a new apk disk into a Wayland desktop: dwl, foot, btop, and dwm in Xwayland.
main stages user/desktop and the pinned sources with debugfs, then boots the
disk once so that the guest installs packages and compiles dwl by itself.
"""
import hashlib
import math
import os
from pathlib import Path
import struct
import subprocess as sp
import sys
import tempfile
import urllib.request
import zlib

import upgrade_disk

CACHE = Path('build/desktop')
SOURCES = {
    'dwl.tar.gz': ('https://codeberg.org/dwl/dwl/archive/v0.7.tar.gz',
                   '5f9ce38a6db8eebbce1df34f93c461a7a5800ddc3c0be2583651494df3c3d41a'),
    'bar.patch': ('https://codeberg.org/dwl/dwl-patches/raw/commit/086f8f45aba99bdc33cb962bce8ccc67f3ca85b7'
                  '/patches/bar/bar-0.7.patch', '6f90d0e25c81613959b236e96d5c3c657ce1051b848270e31f23c65b90b2f343'),
}

RICE = os.environ.get('RICE', '') not in ('', '0') # the look of user/rice


def fetch(name):
    url, digest = SOURCES[name]
    path = CACHE / name
    if not path.exists():
        CACHE.mkdir(parents=True, exist_ok=True)
        with urllib.request.urlopen(url, timeout=60) as reply:
            data = reply.read()
        if hashlib.sha256(data).hexdigest() != digest:
            raise SystemExit(f'{url}: wrong checksum')
        path.write_bytes(data)
    if hashlib.sha256(path.read_bytes()).hexdigest() != digest:
        raise SystemExit(f'{path}: wrong checksum, delete it')
    return path


def files():
    """What goes to /desktop; with RICE=1 the files of user/rice replace or add to it."""
    found = {f.name: f for f in sorted(Path('user/desktop').iterdir())}
    if RICE:
        found.update((f.name, f) for f in sorted(Path('user/rice').iterdir()))
    return [fetch(name) for name in SOURCES] + list(found.values())


def painted(path):
    """The picture that user/rice/paper.c draws, as PNG."""
    with tempfile.TemporaryDirectory() as tmp:
        tool = Path(tmp) / 'paper'
        sp.run([os.environ.get('HOSTCC', 'cc'), '-O2', '-o', tool, 'user/rice/paper.c', '-lm'], check=True)
        _, size, _, data = sp.run([tool], check=True, stdout=sp.PIPE).stdout.split(b'\n', 3)
    width, height = map(int, size.split())
    png(path, width, height, b''.join(b'\0' + data[y * width * 3:(y + 1) * width * 3] for y in range(height)))


def wallpaper(path, width=1920, height=1080):
    """Night sky over three ranges of azure hills."""
    if RICE:
        return painted(path)
    ranges = [(0.62, 0.050, 2.1, 0.4, (38, 58, 110)), (0.74, 0.045, 3.3, 1.9, (27, 41, 82)),
              (0.86, 0.035, 4.7, 4.0, (17, 26, 54))]
    lines = [[height * (base + size * (math.sin(x / width * wave * math.tau / 2 + phase) +
                                       0.35 * math.sin(x / width * wave * 7 + phase * 3))) for x in range(width)]
             for base, size, wave, phase, _ in ranges]
    seed, stars = 7, {}
    for _ in range(420):
        seed = (seed * 1103515245 + 12345) & 0x7fffffff
        x = seed % width
        seed = (seed * 1103515245 + 12345) & 0x7fffffff
        stars[x, (seed >> 8) % (height * 6 // 10)] = 90 + (seed >> 4) % 130
    raw = bytearray()
    for y in range(height):
        k = min(1, y / (height * 0.8))
        sky = tuple(int(a + (b - a) * k * k) for a, b in ((13, 74), (15, 118), (30, 176)))
        raw.append(0)
        row = bytearray(bytes(sky) * width)
        for x in range(width):
            star = stars.get((x, y))
            if star:
                row[3 * x:3 * x + 3] = bytes(min(255, c + star) for c in sky)
        if y > height * 0.5:
            for line, (*_, color) in zip(lines, ranges):
                for x in range(width):
                    if y >= line[x]:
                        row[3 * x:3 * x + 3] = bytes(color)
        raw += row
    png(path, width, height, bytes(raw))


def png(path, width, height, raw):
    def chunk(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data))
    path.write_bytes(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 2, 0, 0, 0)) +
                     chunk(b'IDAT', zlib.compress(raw, 6)) + chunk(b'IEND', b''))


def main(disk):
    disk = Path(disk)
    if disk.exists():
        raise SystemExit(f'{disk} exists')
    parts = files()
    part = disk.with_name(disk.name + '.part')
    env = dict(os.environ, APK_ROOT='1', LOGIN='0', IMG_SIZE=os.environ.get('SIZE', '8G'))
    sp.run(['python3', 'scripts/apk.py', 'prepare'], check=True)
    sp.run(['scripts/mkimg.sh', part, 'build/console.cpio'], check=True, env=env)
    with tempfile.TemporaryDirectory() as tmp:
        paper = Path(tmp) / 'wallpaper.png'
        wallpaper(paper)
        upgrade_disk.debugfs(part, 'mkdir /desktop', *(f'write {f} /desktop/{f.name}' for f in [*parts, paper]))
    good = upgrade_disk.boot(part, '/desktop/install.sh', 'desktop', '4G')
    sp.run(['e2fsck', '-fp', part])
    if not good:
        raise SystemExit(f'the installation failed, {part} holds the attempt')
    part.rename(disk)
    print(f'{disk} is ready, start it with make run-wayland{" RICE=1" if RICE else ""}')


if __name__ == '__main__':
    main(sys.argv[1])
