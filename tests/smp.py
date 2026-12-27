# Run the existing cases in parallel guests: make check with one CPU each, make
# check-smp with several. worker() runs one case or port-sharing chain, retry()
# repeats failures of make check alone. A PATH shim adds -smp.
import argparse
import asyncio
from concurrent.futures import ProcessPoolExecutor, as_completed
import contextlib
import io
import json
import os
from pathlib import Path
import shutil
import sys
import tempfile
from time import monotonic

import console
import disk
import machine
import network
import run
import workflow

# These assert a one-CPU machine, so another count contradicts them by design.
UNIPROCESSOR = {
    'user_preempt': 'samples workers from an EL1 thread, which holds the kernel lock',
    'static_futex': 'expects EINVAL when affinity excludes CPU 0',
    'pie_futex': 'expects EINVAL when affinity excludes CPU 0',
    'ash_info': 'expects nproc to print 1',
    'bash_info': 'expects nproc to print 1',
}
# KVM offers no EL2 to its guests, and no GICv3 on a GICv2 host.
EMULATED = {'boot_el2', 'gicv3_el2', 'gicv3'}
# GIC= changes the interrupt
# controller, PCI=1 moves virtio from MMIO to PCI. KVM=1 runs on the host CPU, with the controller it has.
SHIM = '''#!/bin/sh
PATH=${PATH#*:}
exec qemu-system-x86_64 -smp "$SMP_CPUS" "$@"
''' if machine.X86 else '''#!/bin/sh
for arg do
    shift
    case $arg in
    virt,gic-version=2*) arg="virt,gic-version=$SMP_GIC${arg#virt,gic-version=2}";;
    cortex-a72) test -z "$SMP_KVM" || arg=host;;
    virtio-*-device*) test -z "$SMP_PCI" || arg="${arg%%-device*}-pci${arg#*-device}";;
    esac
    set -- "$@" "$arg"
done
PATH=${PATH#*:}
exec qemu-system-aarch64 ${SMP_KVM:+-accel kvm} -smp "$SMP_CPUS" "$@"
'''


def worker(names, suite, timeout, logs):
    logs = Path(logs)
    logs.mkdir(parents=True, exist_ok=True)
    run.LOGS = console.LOGS = logs
    results = []
    if suite in workflow.SHELLS:
        # Steps share one login, so report them together.
        steps = {n.partition('_')[2] for n in names}
        out, elapsed, start = io.StringIO(), {}, monotonic()
        with contextlib.redirect_stdout(out):
            asyncio.run(console.main(suite, timeout, steps, workflow.setup(steps), elapsed))
        text = out.getvalue()
        good = {n for n in names if f'PASS {n}\n' in text}
        return [(suite, len(good), len(names) - len(good), monotonic() - start, text)]
    for name in names:
        out = io.StringIO()
        start = monotonic()
        with contextlib.redirect_stdout(out):
            try:
                if suite == 'host':
                    ok = workflow.host(name)
                elif '_ext4_' in name:
                    # Repeats run at the same time, each needs a disk of its own.
                    disk.IMAGE = Path(os.environ['SMP_IMAGES']) / f'{logs.name}-{name}.img'
                    ok = disk.test(name, timeout)
                    if not ok and disk.IMAGE.exists():
                        workflow.subprocess.run(['cp', '--sparse=always', disk.IMAGE, logs / f'{name}.img'])
                    disk.IMAGE.unlink(missing_ok=True)
                else:
                    ok = run.run(name, timeout)
                    # These also pass on one CPU, so prove the others came up.
                    if ok and '_smp' in name and \
                            f'cpus={os.environ["SMP_CPUS"]}\n' not in (logs / f'{name}.log').read_text():
                        print(f'FAIL {name} (missing CPUs)')
                        ok = False
            except Exception as error:
                print(f'FAIL {name} ({type(error).__name__}: {error})')
                ok = False
        results.append((name, int(bool(ok)), int(not ok), monotonic() - start, out.getvalue()))
    return results


def fixed_port(name):
    """Host cases that forward or serve the same port of the host."""
    return name in ('netconsole', 'netfallback', 'netdisk', 'nettls')


def heavy(name):
    """Their checker takes 5 GB on the host, two at once can use up its memory."""
    return name.endswith('_ext4_recover')


def retry(failures, logs):
    """Run what failed next to other guests once more, alone. Its logs go to
    logs/alone. Returns the names that failed again."""
    print(f'Again, alone: {" ".join(n for names, *_ in failures for n in names)}', flush=True)
    again = []
    with ProcessPoolExecutor(1) as pool:
        for names, suite, timeout in failures:
            for name, _, bad, _, output in pool.submit(worker, names, suite, timeout, str(logs / 'alone')).result():
                print(output, end='', flush=True)
                again += [name] * bad
    return again


def longest_first(jobs, history):
    """Unknown cases count as long, so that none starts last."""
    def cost(job):
        names, suite = job[:2]
        return history.get(suite, 60) if suite in workflow.SHELLS else sum(history.get(n, 20) for n in names)
    return sorted(jobs, key=cost, reverse=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('cases', nargs='+')
    parser.add_argument('--make', required=True)
    parser.add_argument('--check', action='store_true', help='make check: ignore T=, repeat failures alone')
    parser.add_argument('--cpus', type=int, default=4)
    parser.add_argument('--jobs', type=int, default=0)
    parser.add_argument('--repeat', type=int, default=1)
    parser.add_argument('--timeout', type=int, default=60)
    args = parser.parse_args()
    tests = asyncio.run(workflow.catalog(args.cases))
    names = workflow.select('check' if args.check else 'test', tests)
    skipped = {n for n in names if args.cpus > 1 and n in UNIPROCESSOR}
    kvm = os.environ.get('KVM', '')
    if kvm:
        skipped |= {n for n in names if n in EMULATED}
    selected = {n: tests[n] for n in tests if n in names}
    sys.stdout.flush()
    workflow.build(args.make, selected)
    if 'n' in os.getenv('MAKEFLAGS', '').split(' ', 1)[0]:
        return 0

    root = Path('build/smp')
    shim = root / 'bin'
    shim.mkdir(parents=True, exist_ok=True)
    (shim / machine.QEMU).write_text(SHIM)
    (shim / machine.QEMU).chmod(0o755)
    os.environ['PATH'] = f'{shim.resolve()}:{os.environ["PATH"]}'
    os.environ['SMP_CPUS'] = str(args.cpus)
    os.environ['SMP_KVM'] = kvm
    os.environ['SMP_PCI'] = os.environ.get('PCI', '')
    os.environ['SMP_GIC'] = os.environ.get('GIC') or ('host' if kvm else '2')
    logs = Path('build/test-logs') if args.check else root / f'cpus{args.cpus}'
    shutil.rmtree(logs / 'alone', ignore_errors=True)

    jobs = []
    for i in range(args.repeat):
        where = str(logs if args.repeat == 1 else logs / str(i))
        shells = {}
        for name, suite in selected.items():
            if name in skipped or fixed_port(name):
                continue
            if suite in workflow.SHELLS:
                shells.setdefault(suite, []).append(name)
            else:
                jobs.append(([name], suite, args.timeout, where))
        jobs += [(steps, s, args.timeout, where) for s, steps in shells.items()]
    # These form one chain, all others share the servers of network.shared.
    chain = [n for n in selected if fixed_port(n)]
    ports = [(chain, 'host', args.timeout, str(logs))] if chain else []

    # TCG uses a host thread per CPU. Oversubscription looks like a hang. Under
    # KVM a guest needs little beside its CPUs and some tests mostly wait, so
    # five one-CPU guests share four cores. More fail for lack of time.
    cores = os.cpu_count() or 1
    fast = machine.X86 or kvm
    workers = args.jobs or max(1, cores * 5 // 4 if fast and args.cpus == 1 else cores // (args.cpus + (not fast)))
    past = root / 'times.json'
    history = json.loads(past.read_text()) if past.exists() else {}
    failed, passed, times, failures = [], 0, [], []
    start = monotonic()
    shm = '/dev/shm' if os.access('/dev/shm', os.W_OK) else 'build'
    with network.shared(), tempfile.TemporaryDirectory(prefix='azura-', dir=shm) as images:
        os.environ['SMP_IMAGES'] = images
        with ProcessPoolExecutor(workers) as pool, ProcessPoolExecutor(1, max_tasks_per_child=1) as serial:
            pending = {serial.submit(worker, *j): j for j in ports}
            pending |= {(serial if heavy(j[0][0]) else pool).submit(worker, *j): j for j in longest_first(jobs, history)}
            for future in as_completed(pending):
                names, suite, timeout, _ = pending[future]
                for name, good, bad, seconds, output in future.result():
                    print(output, end='', flush=True)
                    times.append((seconds, name))
                    passed += good
                    failed += [name] * bad
                    if bad:
                        failures.append((names if suite in workflow.SHELLS else [name], suite, timeout))
        parallel = monotonic() - start
        if args.check and failures:
            again = retry(failures, logs)
            passed += len(failed) - len(again)
            alone = sorted(set(failed) - set(again))
            if alone:
                print('Passed only alone:', *alone)
            failed = again
    past.write_text(json.dumps(history | {name: round(s, 3) for s, name in times}))
    if args.check:
        single = {n: s for s, n in times if n in selected}
        totals = {}
        for seconds, name in times:
            suite = selected.get(name, name)
            totals[suite] = totals.get(suite, 0) + seconds
        workflow.summary(selected, single, totals)
        print(f'workers={workers} parallel={parallel:.1f}s')
    for name in sorted(skipped):
        print(f'SKIP {name}: {UNIPROCESSOR.get(name, "needs emulation")}')
    if not args.check:
        print('Slowest 5', *(f'{s:9.3f}s  {n}' for s, n in sorted(times)[:-6:-1]), sep='\n')
    print(f'cpus={args.cpus} passed={passed} failed={len(failed)} skipped={len(skipped)} '
          f'elapsed={monotonic() - start:.1f}s', *sorted(failed))
    return int(bool(failed))


if __name__ == '__main__':
    sys.exit(main())
