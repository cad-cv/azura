# Alpine's stock kernel (aarch64 or x86_64) for make bench-linux. prepare downloads
# linux-virt once with a verified signature, unpacks the raw Image and packs
# tests/bench/linuxinit.c and the modules for virtio and ext4 in an initramfs.
import gzip
import os
from pathlib import Path
import shutil
import struct
import subprocess as sp
import tarfile
import tempfile

import apk
from benchmachine import APK, X86

# Mounting ext4 needs crc32c, which modules.dep does not list.
WANTED = ('crc32c_generic', 'virtio_pci' if X86 else 'virtio_mmio', 'virtio_blk', 'virtio_net', 'virtio-rng', 'ext4')
FILES = ('Image', 'initramfs', 'config', 'release', 'System.map')


# Returns the package, downloading it only if none is cached. Its signature
# must match a key of the pinned alpine-keys package.
def package(bench, out):
    tool = apk.native(bench)
    with tempfile.TemporaryDirectory(dir=bench) as tmp:
        keys, root, new = (Path(tmp) / name for name in ('keys', 'root', 'new'))
        for path in (keys, root, new):
            path.mkdir()
        with tarfile.open(apk.cached(APK + '/' + apk.KEYS)) as archive:
            for entry in archive:
                if entry.name.startswith('etc/apk/keys/') and entry.isfile():
                    (keys / Path(entry.name).name).write_bytes(archive.extractfile(entry).read())
        found = sorted(out.glob('linux-virt-*.apk'))
        if not found:
            args = [tool, '--root', root, '--keys-dir', keys, '--arch', APK, '--no-cache',
                    '--repository', apk.URL + '/main']
            sp.run([*args, '--initdb', 'add'], check=True)
            sp.run([*args, 'fetch', '-o', new, 'linux-virt'], check=True)
            found = list(new.glob('linux-virt-*.apk'))
        sp.run([tool, '--keys-dir', keys, 'verify', *found], check=True, stdout=sp.DEVNULL)
        if found[0].parent == new:
            found = [found[0].replace(out / found[0].name)]
    return found[0]


# An EFI zboot file holds the gzip stream of the raw Image at an offset. On
# x86_64 the firmware starts the bzImage as it is.
def raw(data):
    if X86 or data[4:8] != b'zimg':
        return data
    start, size = struct.unpack_from('<II', data, 8)
    return gzip.decompress(data[start:start + size])


def initramfs(modules, init, path):
    names = {m.name.split('.')[0]: m for m in modules.rglob('*.ko*')}
    depends = {}
    for line in (modules / 'modules.dep').read_text().splitlines():
        name, _, rest = line.partition(':')
        depends[Path(name).name.split('.')[0]] = [Path(d).name.split('.')[0] for d in rest.split()]
    built_in = {Path(line).name.split('.')[0] for line in (modules / 'modules.builtin').read_text().splitlines()}
    order = []

    def add(name):
        for other in depends[name]:
            add(other)
        if name not in order:
            order.append(name)
    for name in WANTED:
        if name.replace('-', '_') not in {b.replace('-', '_') for b in built_in}:
            add(name)
    with tempfile.TemporaryDirectory(dir=path.parent) as tmp:
        tree = Path(tmp)
        (tree / 'modules').mkdir()
        for name in order:
            data = names[name].read_bytes()
            (tree / 'modules' / name).write_bytes(gzip.decompress(data) if names[name].suffix == '.gz' else data)
        (tree / 'modules/order').write_text('\n'.join(order) + '\n')
        shutil.copy(init, tree / 'init')
        listing = '\n'.join(str(p.relative_to(tree)) for p in sorted(tree.rglob('*')))
        path.write_bytes(sp.run(['cpio', '-o', '-H', 'newc', '-R', '0:0', '--quiet'], cwd=tree, check=True,
                                input=listing.encode(), stdout=sp.PIPE).stdout)


def prepare(bench):
    out = bench / 'linux'
    out.mkdir(parents=True, exist_ok=True)
    archive, init = package(bench, out), bench / 'linuxinit'
    made = [out / name for name in FILES]
    newest = max(archive.stat().st_mtime, init.stat().st_mtime, Path(__file__).stat().st_mtime)
    if all(p.exists() and p.stat().st_mtime > newest for p in made):
        return out
    with tempfile.TemporaryDirectory(dir=out) as tmp:
        with tarfile.open(archive) as tar:
            tar.extractall(tmp, filter='data')
        tree = Path(tmp)
        (out / 'Image').write_bytes(raw((tree / 'boot/vmlinuz-virt').read_bytes()))
        shutil.copyfile(next((tree / 'boot').glob('config-*')), out / 'config')
        shutil.copyfile(next((tree / 'boot').glob('System.map-*')), out / 'System.map')
        modules = next((tree / 'lib/modules').iterdir())
        (out / 'release').write_text(modules.name + '\n')
        initramfs(modules, init, out / 'initramfs')
    return out
