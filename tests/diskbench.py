# make bench-disk: time a python3 install and raw disk phases in one guest.
# prepare caches Alpine packages in build/bench, main boots a private image
# twice, checks data after the reset and ends with a strict offline e2fsck.
import bisect
import collections
import functools
import http.server
import json
import os
from pathlib import Path
import re
import select
import shutil
import socket
import subprocess as sp
import sys
import tarfile
import tempfile
import threading
import time

sys.path[:0] = ['scripts', 'tests']
import apk
import benchmachine

BENCH = Path('build/bench').resolve()
MACHINE = benchmachine.APK
REPO = BENCH / 'repo' / MACHINE
KERNEL = os.environ.get('KERNEL', benchmachine.IMAGE)
CPUS = os.environ.get('CPUS', '4')
BOOT = ['-kernel', KERNEL, '-append', 'root=/dev/vda'] # tests/linuxbench.py swaps this.


def prepare():
    REPO.mkdir(parents=True, exist_ok=True)
    tool = apk.native(BENCH)
    if not list(REPO.glob('python3-3*.apk')):
        with tempfile.TemporaryDirectory(dir=BENCH) as tmp:
            keys = Path(tmp) / 'keys'
            keys.mkdir()
            with tarfile.open(apk.cached(MACHINE + '/' + apk.KEYS)) as archive:
                for entry in archive:
                    if entry.name.startswith('etc/apk/keys/') and entry.isfile():
                        (keys / Path(entry.name).name).write_bytes(archive.extractfile(entry).read())
            args = [tool, '--root', Path(tmp) / 'root', '--keys-dir', keys, '--arch', MACHINE,
                    '--no-cache', '--repository', apk.URL + '/main']
            (Path(tmp) / 'root').mkdir()
            sp.run([*args, '--initdb', 'add'], check=True)
            sp.run([*args, 'fetch', '-R', '-o', REPO, 'python3'], check=True)
    if not (REPO / 'APKINDEX.tar.gz').exists():
        key = apk.keypair(BENCH, REPO)
        index = REPO / 'APKINDEX.tar.gz'
        sp.run([tool, '--allow-untrusted', 'index', '--rewrite-arch', MACHINE, '-o', index, *sorted(REPO.glob('*.apk'))],
               check=True, stderr=sp.DEVNULL)
        index.write_bytes(apk.signed(key, index.read_bytes()))
    base = BENCH / 'base.img'
    sources = [Path('build/console.cpio'), BENCH / 'diskbench', REPO / 'APKINDEX.tar.gz']
    if not base.exists() or any(s.stat().st_mtime > base.stat().st_mtime for s in sources):
        with tempfile.TemporaryDirectory(dir=BENCH) as tmp:
            tree = Path(tmp)
            shutil.copytree(REPO.parent, tree / 'repo')
            shutil.copy(BENCH / 'diskbench', tree / 'diskbench')
            (tree / 'bench/small').mkdir(parents=True)
            (tree / 'bench/big').write_bytes(os.urandom(64 << 20))
            for i in range(2000):
                (tree / f'bench/small/{i}').write_bytes(os.urandom(512 + i * 37 % 12000))
            sp.run(['scripts/mkimg.sh', base, 'build/console.cpio'], check=True, stdout=sp.DEVNULL,
                   env=dict(os.environ, APK_ROOT='1', ROOT_TREE=str(tree)))


class Guest:
    def __init__(self, disk, log):
        self.log = log
        self.qmp = str(BENCH / 'qmp.sock')
        self.q = sp.Popen([*benchmachine.qemu(CPUS, disk, self.qmp), *BOOT], stdin=sp.PIPE, stdout=sp.PIPE, stderr=sp.STDOUT)
        self.read()
        benchmachine.pin(self.qmp)

    def read(self, marker=b'# ', limit=600):
        data = b''
        end = time.monotonic() + limit
        while marker not in data:
            wait = end - time.monotonic()
            if wait <= 0 or not select.select([self.q.stdout], [], [], wait)[0]:
                raise TimeoutError(data[-2000:])
            chunk = os.read(self.q.stdout.fileno(), 65536)
            if not chunk:
                raise EOFError(data[-2000:])
            self.log.write(chunk)
            data += chunk
        return data.decode(errors='replace').replace('\r', '')

    def command(self, cmd):
        label = os.environ.get('PROFILE')
        profile = Profile(self.qmp) if label and f' {label} ' in cmd + ' ' else None
        self.q.stdin.write((cmd + '; echo result=$?\n').encode())
        self.q.stdin.flush()
        out = self.read()
        if profile:
            profile.report()
        status = re.search(r'^result=([0-9]+)$', out, re.M)
        if not status or status[1] != '0':
            raise ValueError(f'{cmd}: {out[-2000:]}')
        for line in re.findall(r'^BENCH (.*)$', out, re.M):
            show(line)
        return out

    def stop(self, how):
        self.q.stdin.write(how + b'\n')
        self.q.stdin.flush()


# PROFILE=label samples EL1 PCs over QMP while that phase runs.
class Profile:
    def __init__(self, path):
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.connect(path)
        self.file = self.sock.makefile('rw')
        self.file.readline()
        self.call({'execute': 'qmp_capabilities'})
        self.hits, self.running = [], True
        self.thread = threading.Thread(target=self.loop)
        self.thread.start()

    def call(self, request):
        self.file.write(json.dumps(request) + '\n')
        self.file.flush()
        while True:
            reply = json.loads(self.file.readline())
            if 'return' in reply:
                return reply['return']

    def loop(self):
        while self.running:
            text = self.call({'execute': 'human-monitor-command',
                              'arguments': {'command-line': 'info registers -a'}})
            for cpu in text.split('CPU#')[1:]:
                pc = re.search(r'[PI][CP]=([0-9a-f]+)', cpu)
                lr = re.search(r'X30=([0-9a-f]+)', cpu)
                self.hits.append((int(pc[1], 16), int(lr[1], 16)))
            time.sleep(.002)

    def report(self):
        self.running = False
        self.thread.join()
        self.sock.close()
        table = []
        for line in sp.check_output(['nm', '-n', benchmachine.symbols(KERNEL)], text=True).splitlines():
            address, kind, name = line.split()
            if kind in 'tT':
                table.append((int(address, 16), name))
        starts = [a for a, _ in table]

        def name(pc):
            i = bisect.bisect_right(starts, pc) - 1
            return table[i][1] if pc >> 48 and i >= 0 else 'EL0'
        pcs = collections.Counter(name(pc) for pc, _ in self.hits)
        pairs = collections.Counter((name(pc), name(lr)) for pc, lr in self.hits)
        for title, counts in (('pc', pcs), ('pc < lr', pairs)):
            print(f'-- {title}, {len(self.hits)} samples')
            for key, n in counts.most_common(22):
                print(f'{100 * n / len(self.hits):6.1f}%  {key}')


def show(line):
    name, *fields = line.split()
    v = {k: int(n) for k, n in (f.split('=') for f in fields)}
    print(f"{name:18}{v['wall']:8}{v['user']:8}{v['sys']:8}{v['busy']:8}{v['rd']:8}{v['rdkb']:9}"
          f"{v['wr']:8}{v['wrkb']:9}{v['flush']:6}{v['flushms']:8}", flush=True)


def install(g, port):
    run = '/diskbench run '
    g.command(f'echo /repo >/etc/apk/repositories; cp /repo/{MACHINE}/local.rsa.pub /etc/apk/keys/')
    g.command('mkdir -p /tmp/t; mount -t tmpfs tmpfs /tmp/t')
    # Network only, then disk only, then inflate and inflate plus untar on tmpfs.
    g.command('sleep 3; ' + run + f"download sh -c 'for p in /repo/{MACHINE}/*.apk; do "
              f"wget -q -O /dev/null http://10.0.2.2:{port}/{MACHINE}/${{p##*/}} || exit 1; done'")
    g.command(run + f"read-packages sh -c 'cat /repo/{MACHINE}/*.apk >/dev/null'")
    g.command(f"cp /repo/{MACHINE}/*.apk /tmp/t/")
    g.command(run + "inflate sh -c 'for p in /tmp/t/*.apk; do gzip -dc <$p >/dev/null || exit 1; done'")
    g.command('rm /tmp/t/*')
    g.command('sync')
    g.command(run + 'apk-add apk --no-progress --no-network add python3')
    g.command(run + 'apk-add-sync sync')
    g.command('python3 -c "import json, ssl, sqlite3; print(json.dumps(1))"')


def main():
    prepare()
    logs = Path('build/test-logs')
    logs.mkdir(exist_ok=True)
    handler = functools.partial(http.server.SimpleHTTPRequestHandler, directory=REPO.parent)
    handler.log_message = lambda *a: None
    http.server.SimpleHTTPRequestHandler.log_message = lambda *a: None
    server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    disk = BENCH / 'run.img'
    shutil.copyfile(BENCH / 'base.img', disk)
    print(f"{'ms, KiB':18}{'wall':>8}{'user':>8}{'sys':>8}{'busy':>8}{'reads':>8}{'readKiB':>9}"
          f"{'writes':>8}{'writeKiB':>9}{'flush':>6}{'flushms':>8}")
    with (logs / 'diskbench.log').open('wb', buffering=0) as log:
        g = Guest(disk, log)
        try:
            if 'install' in sys.argv or len(sys.argv) == 1:
                install(g, server.server_port)
            if 'disk' in sys.argv or len(sys.argv) == 1:
                g.command('/diskbench disk /bench')
                # Reset right after sync: only flushed data may be relied on.
                g.q.kill()
                g.q.wait()
                sp.run(['e2fsck', '-fn', disk], check=True, stdout=log, stderr=log)
                sp.run(['e2fsck', '-fp', disk], stdout=log, stderr=log)
                g = Guest(disk, log)
                g.command('/diskbench verify /bench')
                g.command('test ! -e /usr/bin/python3 || python3 -c "import json, ssl, sqlite3"')
            g.stop(b'poweroff')
            g.q.wait(timeout=30)
        finally:
            g.q.kill()
    sp.run(['e2fsck', '-fn', disk], check=True, stdout=sp.DEVNULL, stderr=sp.DEVNULL)
    disk.unlink()
    print('data verified after reset, e2fsck clean')


if __name__ == '__main__':
    main()
