# make bench-linux: the same benchmarks on this kernel and on Alpine's stock
# kernel, alternating boots of the same image in the same QEMU. main runs the
# suites (micro, scale, build, disk), report prints tables from all runs so far.
# profile TEST... samples PCs, see tests/linuxprofile.py. The kind old is the
# kernel in OLD=, to compare two of ours. RESULTS= names another file.
import functools
import http.server
import json
import os
from pathlib import Path
import re
import shutil
import statistics
import subprocess as sp
import sys
import threading
import time

sys.path[:0] = ['scripts', 'tests']
import benchmachine
import buildbench
import diskbench
import linuxkernel
import linuxprofile
from diskbench import BENCH, Guest

TOOLS = ('callbench', 'ipcbench', 'scalebench')
SUITES = {'micro': 5, 'scale': 5, 'build': 2, 'disk': 3} # rounds
RESULTS = Path(os.environ.get('RESULTS', BENCH / 'linux/results.jsonl'))
# linux is the kernel as Alpine ships it. fast drops the Spectre and KPTI
# mitigations, which this kernel does not have either.
APPEND = {
    'linux': f'console={benchmachine.CONSOLE} quiet loglevel=1 panic=-1',
    'fast': f'console={benchmachine.CONSOLE} quiet loglevel=1 panic=-1 nokaslr mitigations=off',
}

OURS = {'ours': diskbench.KERNEL, 'old': os.environ.get('OLD')}
TITLES = {'ours': 'ours', 'old': 'old', 'linux': 'Linux', 'fast': 'Linux fast'}


def boot(kind):
    if kind in OURS:
        diskbench.BOOT = ['-kernel', OURS[kind], '-append', 'root=/dev/vda']
    else:
        out = BENCH / 'linux'
        diskbench.BOOT = ['-kernel', out / 'Image', '-initrd', out / 'initramfs', '-append', APPEND[kind],
                          '-no-reboot']


# Copies an image and puts the benchmark programs into the copy.
def image(base, tools=()):
    disk = BENCH / 'linux/run.img'
    sp.run(['cp', '--sparse=always', base, disk], check=True)
    for tool in tools:
        sp.run(['debugfs', '-w', '-R', f'write {BENCH / tool} {tool}', disk], check=True,
               stdout=sp.DEVNULL, stderr=sp.DEVNULL)
    return disk


def lines(text, tag):
    for m in re.finditer(rf'^{tag} (\S+) (.*)$', text, re.M):
        yield m[1], {k: float(v) for k, v in re.findall(r'(\w+)=([-0-9.]+)', m[2])}


def micro(kind, log, name='micro'):
    disk = image(buildbench.IMAGE, TOOLS)
    out = {}
    guest = Guest(disk, log)
    try:
        only = f"ONLY={os.environ['ONLY']} " if 'ONLY' in os.environ else ''
        if name == 'micro':
            text = guest.command(only + '/callbench /work/bench') + guest.command(only + '/ipcbench')
            out = dict(lines(text, 'MICRO'))
            text = guest.command('/procbench /work')
            out.update(('procbench:' + k, v) for k, v in lines(text, 'MICRO'))
        else:
            out = dict(lines(guest.command(only + '/scalebench /work'), 'SCALE'))
        guest.command('dmesg | tail -5')
        buildbench.finish(guest)
    finally:
        guest.q.kill()
        guest.q.wait()
    return out


def build(kind, log):
    guest = Guest(image(buildbench.IMAGE), log)
    try:
        out = buildbench.build(guest)
        guest.command('test "$(/work/plain/hello)" = "Hello, world!"')
        buildbench.finish(guest)
    finally:
        guest.q.kill()
        guest.q.wait()
    return out


# Boots twice: the second one deletes the small files with a cold cache.
def disk(kind, log):
    handler = functools.partial(http.server.SimpleHTTPRequestHandler, directory=diskbench.REPO.parent)
    http.server.SimpleHTTPRequestHandler.log_message = lambda *a: None
    server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    out = {}

    def show(line):
        name, *fields = line.split()
        out[name] = {k: int(v) for k, v in (f.split('=') for f in fields)}
    diskbench.show = show
    path = image(BENCH / 'base.img')
    try:
        for step in range(2):
            guest = Guest(path, log)
            try:
                if step:
                    guest.command('/diskbench verify /bench')
                else:
                    diskbench.install(guest, server.server_port)
                    guest.command('/diskbench disk /bench')
                buildbench.finish(guest)
            finally:
                guest.q.kill()
                guest.q.wait()
    finally:
        server.shutdown()
    return out


def load():
    return os.getloadavg()[0]


# A pkill of every QEMU on a shared host is no result, so boot again.
def attempt(run, kind, log):
    for _ in range(5):
        try:
            return run(kind, log)
        except EOFError as error:
            if 'terminating on signal' not in str(error):
                raise
            print(f'{kind}: QEMU was killed from outside, starting over', flush=True)
    raise EOFError('killed five times')


def prepare(suites, log):
    boot('ours')
    diskbench.show = lambda line: None
    if set(suites) - {'disk'}:
        buildbench.prepare(log)
    if 'disk' in suites:
        diskbench.prepare()
    linuxkernel.prepare(BENCH)


def measure(suites, kinds, rounds):
    logs = Path('build/test-logs')
    logs.mkdir(exist_ok=True)
    with (logs / 'linuxbench.log').open('ab', buffering=0) as log:
        prepare(suites, log)
        for suite in suites:
            for turn in range(rounds or SUITES[suite]):
                # Another kernel goes first each time.
                for kind in kinds[turn % len(kinds):] + kinds[:turn % len(kinds)]:
                    before, start = load(), time.time()
                    boot(kind)
                    diskbench.show = lambda line: None
                    log.write(f'\n== {suite} {kind} {turn}\n'.encode())
                    run = {'micro': micro, 'build': build, 'disk': disk,
                           'scale': functools.partial(micro, name='scale')}[suite]
                    values = attempt(run, kind, log)
                    entry = dict(suite=suite, kind=kind, cpus=int(diskbench.CPUS), when=int(start), seconds=round(time.time() - start),
                                 load=[round(before, 1), round(load(), 1)], values=values)
                    with RESULTS.open('a') as f:
                        f.write(json.dumps(entry) + '\n')
                    print(f"{suite} {kind} round {turn + 1}: {entry['seconds']} s, load {entry['load']}", flush=True)


def spread(values):
    return max(values) / min(values) if min(values) > 0 else 0


# Median over boots for each kernel and max/min over boots in parentheses. The
# ratios are in time, so above 1 we are slower than that kernel.
def report():
    runs = [json.loads(line) for line in RESULTS.read_text().splitlines()]
    for suite, cpus in sorted({(r['suite'], r['cpus']) for r in runs}, key=lambda x: (-x[1], list(SUITES).index(x[0]))):
        chosen = [r for r in runs if (r['suite'], r['cpus']) == (suite, cpus)]
        key = {'micro': 'us', 'scale': 'rate'}.get(suite, 'wall')
        data = {}
        for r in chosen:
            for name, v in r['values'].items():
                data.setdefault(name, {}).setdefault(r['kind'], []).append(v[key])
        kinds = [k for k in TITLES if any(r['kind'] == k for r in chosen)]
        counts = {k: sum(r['kind'] == k for r in chosen) for k in kinds}
        loads = [x for r in chosen for x in r['load']]
        print(f"\n{suite}, {cpus} cores, boots {counts}, host load {min(loads)} to {max(loads)}\n")
        others, rows = [k for k in kinds if k != 'ours'], []
        for name, v in data.items():
            if len(v) < len(kinds):
                continue
            mid = {k: statistics.median(x) for k, x in v.items()}
            ratios = [mid[k] / mid['ours'] if key == 'rate' else mid['ours'] / mid[k] for k in others if 'ours' in mid]
            cells = [f"{mid[k]:.{2 if mid[k] < 100 else 0}f} ({spread(v[k]):.2f})" for k in kinds]
            cells += [f'{r:.2f}' for r in ratios]
            rows.append((ratios[-1] if ratios else 0, f"| {name} | {' | '.join(cells)} |"))
        titles = [TITLES[k] for k in kinds] + [f'to {TITLES[k]}' for k in others if 'ours' in kinds]
        print(f"| {key} | {' | '.join(titles)} |\n|{'---|' * (len(titles) + 1)}")
        for _, row in rows if suite == 'scale' else sorted(rows, reverse=True):
            print(row)


def main():
    args = sys.argv[1:]
    if args == ['report']:
        return report()
    if args[:1] == ['profile']:
        with open('build/test-logs/linuxprofile.log', 'wb', buffering=0) as log:
            prepare(['micro'], log)
            for kind in os.environ.get('KINDS', 'ours').split(','):
                linuxprofile.profile(kind, args[1:], image, boot, log)
        return
    kinds = os.environ.get('KINDS', 'ours,linux,fast').split(',')
    try:
        measure(args or list(SUITES), kinds, int(os.environ.get('ROUNDS', 0)))
    finally:
        (BENCH / 'linux/run.img').unlink(missing_ok=True)
    report()


if __name__ == '__main__':
    main()
