# Who holds and who waits for the kernel lock: runs scaling tests on a kernel
# built with make LOCKSTAT=1 (KERNEL= names it) and prints /proc/lockstat per
# system call or exception. "lockprofile.py TEST...", with PROCS= and CPUS=.
import io
import os
import re
import sys

sys.path[:0] = ['scripts', 'tests']
import buildbench
import linuxbench
from diskbench import CPUS, Guest

SECONDS = 2
PROCS = os.environ.get('PROCS', '4')
NAMES = {35: 'unlinkat', 56: 'openat', 57: 'close', 63: 'read', 64: 'write', 67: 'pread', 79: 'newfstatat',
         93: 'exit', 94: 'exit_group', 98: 'futex', 113: 'clock_gettime', 129: 'kill', 134: 'sigaction',
         135: 'sigprocmask', 172: 'getpid', 173: 'getppid', 214: 'brk', 215: 'munmap', 220: 'clone', 221: 'execve',
         222: 'mmap', 226: 'mprotect', 260: 'wait4', 96: 'set_tid_address', 101: 'nanosleep', 122: 'setaffinity',
         544: 'fetch fault', 548: 'data fault', 576: 'interrupt', 577: 'idle'}


def counters(guest):
    text = guest.command('cat /proc/lockstat')
    return {int(m[1]): [int(v) for v in m[2].split()] for m in re.finditer(r'^(\d+) (\d+ \d+ \d+ \d+)$', text, re.M)}


def main(tests):
    linuxbench.boot('ours')
    guest = Guest(linuxbench.image(buildbench.IMAGE, ('scalebench',)), io.BytesIO())
    try:
        for test in tests:
            guest.command('true')
            before = counters(guest)
            guest.command(f'PROCS={PROCS} SPIN={SECONDS} ONLY={test} /scalebench /work')
            after = counters(guest)
            rows = [(k, *(a - b for a, b in zip(v, before.get(k, [0] * 4)))) for k, v in after.items()]
            hold = sum(r[4] for r in rows)
            # Idle CPUs wait for the lock only to leave it again.
            wait = sum(r[3] for r in rows if r[0] != 577)
            print(f'{test}, {PROCS} processes on {CPUS} CPUs: lock held {hold / SECONDS / 1e7:.0f} % of the time, '
                  f'{wait / SECONDS / 1e9:.2f} CPUs wait')
            for key, count, waited, waiting, held in sorted(rows, key=lambda r: -r[4])[:int(os.environ.get("TOP", 8))]:
                if count:
                    print(f'  {NAMES.get(key, key)!s:14} {count / SECONDS:9.0f}/s  waited {100 * waited / count:3.0f} %  '
                          f'held {held / count:6.0f} ns  waits {waiting / count:7.0f} ns  {100 * held / max(hold, 1):3.0f} % of holding')
        buildbench.finish(guest)
    finally:
        guest.q.kill()
        guest.q.wait()


if __name__ == '__main__':
    main(sys.argv[1:])
