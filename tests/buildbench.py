# make bench-build: time GNU hello's ./configure and make in one guest.
# prepare caches Alpine's gcc closure and the source in build/bench and lets a
# guest install them once. main boots a private copy, compares both builds.
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess as sp
import sys
import tarfile
import tempfile

sys.path[:0] = ['scripts', 'tests']
import apk
import diskbench
from diskbench import BENCH, MACHINE, Guest

REPO = BENCH / 'build-repo' / MACHINE
IMAGE = BENCH / 'build.img'
HELLO = 'hello-2.12.1'
SOURCE = BENCH / (HELLO + '.tar.gz')
SHA256 = '8d99142afd92576f30b0cd7cb42a8dc6809998bc5d607d88761f512e26c7db20'


def fetch(tool):
    if not SOURCE.exists():
        part = SOURCE.with_suffix('.part')
        sp.run(['curl', '-fsSL', '--proto', '=https', '-o', part,
                f'https://ftp.gnu.org/gnu/hello/{SOURCE.name}'], check=True)
        part.replace(SOURCE)
    if hashlib.sha256(SOURCE.read_bytes()).hexdigest() != SHA256:
        raise ValueError('bad checksum ' + SOURCE.name)
    index = REPO / 'APKINDEX.tar.gz'
    if index.exists():
        return
    shutil.rmtree(REPO, ignore_errors=True)
    REPO.mkdir(parents=True)
    with tempfile.TemporaryDirectory(dir=BENCH) as tmp:
        keys, root = Path(tmp) / 'keys', Path(tmp) / 'root'
        keys.mkdir()
        root.mkdir()
        with tarfile.open(apk.cached(MACHINE + '/' + apk.KEYS)) as archive:
            for entry in archive:
                if entry.name.startswith('etc/apk/keys/') and entry.isfile():
                    (keys / Path(entry.name).name).write_bytes(archive.extractfile(entry).read())
        args = [tool, '--root', root, '--keys-dir', keys, '--arch', MACHINE, '--no-cache',
                '--repository', apk.URL + '/main']
        sp.run([*args, '--initdb', 'add'], check=True)
        sp.run([*args, 'fetch', '-R', '-o', REPO, 'gcc', 'make', 'musl-dev'], check=True)
    key = apk.keypair(BENCH, REPO)
    sp.run([tool, '--allow-untrusted', 'index', '--rewrite-arch', MACHINE, '-o', index,
            *sorted(REPO.glob('*.apk'))], check=True, stderr=sp.DEVNULL)
    index.write_bytes(apk.signed(key, index.read_bytes()))


def finish(guest):
    guest.stop(b'poweroff')
    guest.q.wait(timeout=60)


def prepare(log):
    fetch(apk.native(BENCH))
    sources = [Path('build/console.cpio'), BENCH / 'procbench', BENCH / 'diskbench',
               REPO / 'APKINDEX.tar.gz', SOURCE, Path('scripts/mkimg.sh')]
    if IMAGE.exists() and all(s.stat().st_mtime < IMAGE.stat().st_mtime for s in sources):
        return
    part = IMAGE.with_suffix('.part')
    with tempfile.TemporaryDirectory(dir=BENCH) as tmp:
        tree = Path(tmp)
        shutil.copytree(REPO.parent, tree / 'repo')
        for tool in ('procbench', 'diskbench'):
            shutil.copy(BENCH / tool, tree / tool)
        (tree / 'work').mkdir()
        with tarfile.open(SOURCE) as archive:
            archive.extractall(tree / 'work', filter='data')
        sp.run(['scripts/mkimg.sh', part, 'build/console.cpio'], check=True, stdout=sp.DEVNULL,
               env=dict(os.environ, APK_ROOT='1', ROOT_TREE=str(tree)))
    guest = Guest(part, log)
    try:
        guest.command(f'echo /repo >/etc/apk/repositories; cp /repo/{MACHINE}/local.rsa.pub /etc/apk/keys/')
        guest.command('apk --no-progress --no-network add gcc make musl-dev')
        guest.command(f'test -x /work/{HELLO}/configure && rm -r /repo')
        finish(guest)
    finally:
        guest.q.kill()
    sp.run(['e2fsck', '-fn', part], check=True, stdout=log, stderr=log)
    part.replace(IMAGE)


def cores(text):
    return {m[1]: int(m[2]) + int(m[3])
            for m in re.finditer(r'^cpu(\d+) (\d+) 0 (\d+)', text, re.M)}


# Wall, user and sys in ms, then busy milliseconds of each core. Parallelism
# is CPU time over wall time, including time spent spinning on a lock.
def phase(guest, name, where, cmd):
    before = cores(guest.command('cat /proc/stat'))
    out = guest.command(f"cd {where}; /diskbench run {name} sh -c '{cmd} >/tmp/{name}.log 2>&1'"
                        f' || {{ tail -30 /tmp/{name}.log; false; }}')
    after = cores(guest.command('cat /proc/stat'))
    v = {k: int(n) for k, n in re.findall(r'(\w+)=(\d+)', re.search(r'^BENCH .*$', out, re.M)[0])}
    busy = ' '.join(str(10 * (after[c] - before[c])) for c in sorted(after))
    print(f"{name:16}{v['wall']:8}{v['user']:8}{v['sys']:8}{v['busy']:8}"
          f"{(v['user'] + v['sys']) / v['wall']:7.2f}  {busy}", flush=True)
    return v


def build(guest):
    # config.guess does not know this kernel's uname, so name the platform.
    configure = f'/work/{HELLO}/configure --build={MACHINE}-alpine-linux-musl'
    print(f"{'ms':16}{'wall':>8}{'user':>8}{'sys':>8}{'disk':>8}{'cores':>7}  busy per core")
    guest.command('mkdir -p /work/plain /work/cached')
    return {
        'configure': phase(guest, 'configure', '/work/plain', configure),
        'configure-C-1': phase(guest, 'configure-C-1', '/work/cached', configure + ' -C'),
        'configure-C-2': phase(guest, 'configure-C-2', '/work/cached', configure + ' -C'),
        'make': phase(guest, 'make', '/work/plain', 'make'),
        'make-j4': phase(guest, 'make-j4', '/work/cached', 'make -j4'),
    }


def main():
    diskbench.show = lambda line: None
    logs = Path('build/test-logs')
    logs.mkdir(exist_ok=True)
    disk = BENCH / 'build-run.img'
    with (logs / 'buildbench.log').open('wb', buffering=0) as log:
        prepare(log)
        shutil.copyfile(IMAGE, disk)
        guest = Guest(disk, log)
        try:
            if 'micro' in sys.argv or len(sys.argv) == 1:
                for line in re.findall(r'^MICRO (\S+) us=(\S+)', guest.command('/procbench /work'), re.M):
                    print(f'{line[0]:16}{line[1]:>8} us')
            if 'build' in sys.argv or len(sys.argv) == 1:
                build(guest)
                # Both trees must hold the same code. Debug information names
                # the build directory and feeds the build ID, so drop them.
                guest.command('cd /work; test "$(./plain/hello)" = "Hello, world!" && test "$(./cached/hello)" = '
                              '"Hello, world!" && cmp plain/config.h cached/config.h')
                guest.command('for d in plain cached; do cd /work/$d; strip -g -R .note.gnu.build-id hello '
                              '$(find . -name "*.o") && md5sum hello $(find . -name "*.o" | sort) >/tmp/$d.sums; done; '
                              'cd /; test $(wc -l </tmp/plain.sums) -gt 30 && cmp /tmp/plain.sums /tmp/cached.sums')
            finish(guest)
        finally:
            guest.q.kill()
    sp.run(['e2fsck', '-fn', disk], check=True, stdout=sp.DEVNULL, stderr=sp.DEVNULL)
    disk.unlink()
    print('builds identical, e2fsck clean' if 'micro' not in sys.argv else 'e2fsck clean')


if __name__ == '__main__':
    main()
