# make bench-linux PHASE='profile TEST...': where one benchmark spends its time.
# Sampler reads each core's PC and LR from the memory of QEMU, its child, so it
# never waits. "info registers" holds QEMU's global lock instead and mostly
# sees eret and timer reads, which need that lock too. KINDS=fast is for Linux.
# Under KVM the registers are in the host kernel, so there the guest is stopped
# for each sample. PROCS=4 of the scaling tests is what gets sampled.
import bisect
import collections
import os
import re
import struct
import subprocess as sp
import threading
import time

import buildbench
import benchmachine
import diskbench
from benchmachine import Monitor
from diskbench import BENCH, Guest

SECONDS = int(os.environ.get('SAMPLE', 4))
PROCS = int(os.environ.get('PROCS', 4))
LEAST = float(os.environ.get('LEAST', 1)) # percent a caller needs to be named
IDLE = ('cpu_idle', 'idle_dispatch', 'cpu_idle_wait', 'poll_work', 'cpu_do_idle', 'default_idle_call',
        'arch_cpu_idle', 'do_idle')


def symbols(kind):
    if kind in ('ours', 'old'):
        text = sp.check_output(['nm', '-n', benchmachine.symbols(diskbench.BOOT[1])], text=True)
    else:
        text = (BENCH / 'linux/System.map').read_text()
    table = []
    for line in text.splitlines():
        fields = line.split()
        if len(fields) == 3 and fields[1] in 'tT' and not fields[2].startswith('$'):
            table.append((int(fields[0], 16), fields[2]))
    return sorted(table)


# QEMU keeps X0 to X30, SP and PC of a core as 33 consecutive words. Stop the
# guest once, ask for the values and look for them on the heap.
def locate(guest):
    monitor = Monitor(guest.qmp)
    # Values repeat in stale copies, so keep addresses that follow the guest.
    found = None
    for _ in range(3):
        monitor.call('stop')
        text = monitor.call('human-monitor-command', **{'command-line': 'info registers -a'})
        places = []
        for cpu in text.split('CPU#')[1:]:
            words = [int(re.search(rf'X{i:02d}=([0-9a-f]+)', cpu)[1], 16) for i in range(31)]
            words += [int(re.search(r' SP=([0-9a-f]+)', cpu)[1], 16), int(re.search(r'PC=([0-9a-f]+)', cpu)[1], 16)]
            places.append(search(guest.q.pid, struct.pack('<33Q', *words)))
        monitor.call('cont')
        found = places if found is None else [a & b for a, b in zip(found, places)]
        time.sleep(.05)
    monitor.close()
    if any(len(p) != 1 for p in found):
        raise ValueError(f'CPU state not found: {found}')
    return [p.pop() for p in found]


def search(pid, pattern):
    hits = set()
    with open(f'/proc/{pid}/maps') as maps, open(f'/proc/{pid}/mem', 'rb', buffering=0) as mem:
        for line in maps:
            m = re.match(r'([0-9a-f]+)-([0-9a-f]+) rw-p \S+ \S+ 0 +(\S*)', line)
            if not m or m[3] not in ('', '[heap]') or int(m[2], 16) - int(m[1], 16) > 256 << 20:
                continue
            start, end = int(m[1], 16), int(m[2], 16)
            try:
                data = os.pread(mem.fileno(), end - start, start)
            except OSError: # Some device mappings refuse.
                continue
            at = data.find(pattern)
            while at >= 0:
                hits.add(start + at)
                at = data.find(pattern, at + 8)
    return hits


# Program counter and return address of each core. All of our functions keep a
# frame pointer, Linux does not.
class Stopper:
    def __init__(self, guest, frames):
        self.hits, self.running, self.frames = [], True, frames
        self.cores = int(diskbench.CPUS)
        self.monitor = Monitor(guest.qmp)
        self.thread = threading.Thread(target=self.loop)
        self.thread.start()

    def say(self, line):
        return self.monitor.call('human-monitor-command', **{'command-line': line})

    def loop(self):
        while self.running:
            self.monitor.call('stop')
            text = self.say('info registers -a')
            for core, cpu in enumerate(text.split('CPU#')[1:]):
                pc, bp = (int(re.search(rf'{r}=([0-9a-f]+)', cpu)[1], 16) for r in ('RIP', 'RBP'))
                caller = 0
                if self.frames and pc >> 47 and bp >> 47:
                    m = re.search(r': 0x([0-9a-f]+)', self.say(f'x /1gx {bp + 8:#x}'))
                    caller = int(m[1], 16) if m else 0
                self.hits.append((core, pc, caller))
            self.monitor.call('cont')
            time.sleep(.004)

    def finish(self):
        self.running = False
        self.thread.join()
        self.monitor.close()
        return self.hits


class Sampler:
    def __init__(self, guest, places):
        self.hits, self.running = [], True
        self.mem = os.open(f'/proc/{guest.q.pid}/mem', os.O_RDONLY)
        self.places = places
        self.thread = threading.Thread(target=self.loop)
        self.thread.start()

    def loop(self):
        while self.running:
            for core, place in enumerate(self.places):
                lr, _, pc = struct.unpack('<3Q', os.pread(self.mem, 24, place + 240))
                self.hits.append((core, pc, lr))
            time.sleep(.0005)

    def finish(self):
        self.running = False
        self.thread.join()
        os.close(self.mem)
        return self.hits


# Shares are per core that is not idle, so waiting for a lock counts.
def report(hits, cores, table, top=int(os.environ.get('TOP', 18))):
    starts = [a for a, _ in table]

    def name(pc):
        i = bisect.bisect_right(starts, pc) - 1
        if not pc >> 48:
            return 'EL0'
        return table[i][1] if i >= 0 and pc < starts[-1] else 'module'
    named = [(name(pc), name(lr)) for _, pc, lr in hits]
    busy = [(a, b) for a, b in named if a not in IDLE]
    print(f'  {len(named)} samples, {cores * len(busy) / len(named):.2f} busy cores, shares of their time:')
    callers = collections.defaultdict(collections.Counter)
    for a, b in busy:
        callers[a][b] += 1
    for a, n in collections.Counter(a for a, _ in busy).most_common(top):
        by = ', '.join(f'{b} {100 * m / len(busy):.1f}' for b, m in callers[a].most_common(int(3 / LEAST) if LEAST < 1 else 3)
                       if a != 'EL0' and 100 * m >= LEAST * len(busy))
        print(f'  {100 * n / len(busy):5.1f}%  {a}' + (f'  (lr: {by})' if by else ''))


def program(test):
    if test.startswith('scale:'):
        return 'scalebench', test[6:]
    with open('tests/bench/ipcbench.c') as f:
        return ('ipcbench' if f'"{test}"' in f.read() else 'callbench'), test


def profile(kind, tests, image, boot, log):
    table = symbols(kind)
    boot(kind)
    guest = Guest(image(buildbench.IMAGE, ('callbench', 'ipcbench', 'scalebench')), log)
    try:
        guest.command('true')
        places = None if benchmachine.X86 else locate(guest)
        for test in tests:
            tool, only = program(test)
            where = '/work' if tool == 'scalebench' else '/work/bench'
            print(f'{test} on {kind}')
            guest.q.stdin.write(f'PROCS={PROCS} SPIN={SECONDS} ONLY={only} /{tool} {where}\n'.encode())
            guest.q.stdin.flush()
            guest.read(b'SPIN begin')
            sampler = Sampler(guest, places) if places else Stopper(guest, kind in ('ours', 'old'))
            time.sleep(SECONDS - .5)
            hits = sampler.finish()
            guest.read(b'SPIN end')
            report(hits, int(diskbench.CPUS), table)
            guest.read()
        buildbench.finish(guest)
    finally:
        guest.q.kill()
        guest.q.wait()
        os.unlink(BENCH / 'linux/run.img')
