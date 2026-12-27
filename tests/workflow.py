# Select host, QEMU and console cases for Make. main builds only needed images,
# then execute records timings while the existing runners check each result.
import argparse
import asyncio
from collections import defaultdict
from fnmatch import fnmatchcase
import os
from pathlib import Path
import re
import subprocess
import sys
from time import monotonic

import console
import machine
import run
import disk

HOST = {
    "netdisk": [sys.executable, "-B", "tests/netextended.py", "netdisk"],
    "nettls": [sys.executable, "-B", "tests/netextended.py", "nettls"],
    "netfallback": [sys.executable, "-B", "tests/netconsole.py", "--fallback"],
    "netconsole": [sys.executable, "-B", "tests/netconsole.py"],
    'power_cycles': [sys.executable, '-B', 'tests/power.py'],
    'toolchain': [sys.executable, '-B', 'tests/toolchain.py'],
    'runner': [sys.executable, '-B', 'tests/runner_test.py'],
    'fbterm_pixels': ['./build/fbterm-test'],
    'fsck_codes': ['./build/fsck-test'],
    'console_login': [sys.executable, '-B', 'tests/login.py'],
    'pci_devices': [sys.executable, '-B', 'tests/pcidev.py'],
    'root_fsck': [sys.executable, '-B', 'tests/rootfsck.py'],
    'ext4_extents': [sys.executable, '-B', 'tests/extents.py'],
}
if machine.X86:
    HOST['uefi_boot'] = [sys.executable, '-B', 'tests/uefi.py']
    for case in ('pci', 'nvme', 'ena', 'loader', 'storage'):
        HOST['aws_' + case] = [sys.executable, '-B', f'tests/aws/{case}.py']
    for case in ('cpus', 'ram'):
        HOST['aws_' + case] = [sys.executable, '-B', 'tests/aws/scale.py', case]
SHELLS = {'ash': 'build/ash.elf', 'bash': 'build/kernel.elf'}
SLOW = {'inetlimits', 'inetbulk', 'cowstress', 'thstress', 'sockstress', 'thlife', 'thmm', 'thmmexit',
        'sigtime', 'proctasks', 'thfork', 'ext4_cycles', 'ext4_remount', 'ext4_full', 'ext4_write', 'ext4_depth', 'stress'}
CORE = {'Makefile', 'kernel/sched.c', 'kernel/vm.c', 'kernel/pages.c', 'kernel/syscall.c'}


async def catalog(cases):
    tests = dict.fromkeys(HOST, 'host')
    for name in cases:
        tests[name] = {'static': 'static', 'pie': 'PIE'}.get(name.partition('_')[0], 'kernel')
    for shell in SHELLS:
        async def register(name, *actions):
            tests[f'{shell}_{name}'] = shell
        await console.scenarios(shell, register)
    return tests


def slow(name):
    return name in ('power_cycles', 'netfallback', 'netdisk') or name.partition('_')[2] in SLOW or 'stress' in name or 'soak' in name or 'fuzz' in name


def quick(tests):
    return {name for name, suite in tests.items()
            if suite in ('host', 'kernel', 'static') and not slow(name)
            or name in ('ash_echo', 'bash_echo')}


def changed(tests):
    ref = os.environ.get('REF', 'HEAD')
    def paths(*args):
        data = subprocess.check_output(['git', *args])
        return set(os.fsdecode(data).split('\0')) - {''}

    files = paths('diff', '--name-only', '--no-renames', '-z', '--end-of-options', ref, '--')
    files |= paths('ls-files', '--others', '--exclude-standard', '-z')
    rules = []
    for line in Path('tests/deps.map').read_text().splitlines():
        fields = line.partition('#')[0].split()
        if fields:
            rules.append(fields)
    reasons = defaultdict(list)
    fallback = []
    for path in sorted(files):
        if path in CORE or path.startswith('arch/'):
            fallback.append(f'{path} (core)')
            continue
        matches = set()
        for pattern, *selectors in rules:
            if fnmatchcase(path, pattern):
                for selector in selectors:
                    target = selector.replace('{stem}', Path(path).stem)
                    matches.update(n for n in tests if fnmatchcase(n, target))
        if not matches:
            fallback.append(f'{path} (unmapped)')
        for name in matches:
            if not slow(name):
                reasons[name].append(path)
    if fallback:
        print('check-quick fallback for', ', '.join(fallback))
        reasons = dict.fromkeys(quick(tests), ['check-quick fallback'])
    for name in tests:
        if name in reasons:
            print(f'SELECT {name} <- {", ".join(reasons[name])}')
    if not reasons:
        print(f'No eligible tests for changes since {ref}')
    return reasons


def select(goal, tests):
    if goal in ('check', 'check-serial'):
        return tests
    pattern = os.environ.get('T')
    if pattern and goal in ('test', 'check-quick', 'check-changed'):
        if pattern.startswith('re:'):
            regex = re.compile(pattern[3:])
            names = {n for n in tests if regex.search(n)}
        else:
            names = {n for n in tests if fnmatchcase(n, pattern)}
        if not names:
            raise SystemExit(f'No tests match {pattern!r}')
        return names
    if goal == 'check-quick':
        return quick(tests)
    if goal == 'check-changed':
        return changed(tests)
    suites = {'check-host': ('host',), 'check-kernel': ('kernel',),
              'check-musl': ('static', 'PIE'), 'check-shell': SHELLS}
    return {n for n, suite in tests.items() if goal == 'test' or suite in suites[goal]}


def build(make, selected):
    targets = set()
    for name, suite in selected.items():
        if suite in SHELLS:
            targets.add(SHELLS[suite])
        elif name in ('netconsole', 'netfallback', 'netdisk', 'nettls', 'root_fsck', 'console_login', 'pci_devices'):
            targets.add('build/kernel.elf')
        elif name == 'power_cycles':
            targets.update(('build/kernel.elf', 'build/power-test'))
        elif name == 'fbterm_pixels':
            targets.add('build/fbterm-test')
        elif name == 'fsck_codes':
            targets.add('build/fsck-test')
        elif name.startswith('aws_'):
            targets.update(('build/kernel.elf', 'build/aws/rawio', 'build/aws/allcpus', 'build/aws/huge', 'build/aws/enadev', 'build/aws/loader.elf'))  # image() makes it .efi
        elif suite != 'host':
            targets.add(f'build/ktest/{name}.elf')
    if targets:
        # Inherit the GNU Make jobserver pipe for -j builds.
        subprocess.run([make, '-s', '--no-print-directory', *sorted(map(machine.image, targets))],
                       close_fds=False, check=True)


# Console cases share a login. Replay setup in original scenario order.
def setup(names):
    required = {'boot'}
    chains = [
        'signals exit_signal', 'vi vi_wq vi_result', 'vi vi_saved',
        'interrupt_setup find_interrupt pipeline_status reaped',
        'variable heredoc', 'cwd subshell', 'read read_value',
        'variable respawn fresh', 'stop jobs bg running stop_again fg interrupt',
    ]
    for mode in ('static', 'pie'):
        prefix = f'thjob-{mode}_'
        chains.extend([prefix + 'stop ' + prefix + part for part in ('ps', 'top')])
        chains.append(' '.join(prefix + part for part in ('stop', 'resume', 'status')))
    for chain in chains:
        steps = chain.split()
        for i, name in enumerate(steps):
            if name in names:
                required.update(steps[:i])
    return required - names


def host(name):
    log = run.LOGS / f'{name}.log'
    with log.open('wb') as output:
        result = subprocess.run(HOST[name], stdout=output, stderr=subprocess.STDOUT)
    lines = log.read_text(errors='replace').splitlines()
    if result.returncode or f'PASS {name}' not in lines:
        if not any(line.startswith('FAIL ') for line in lines[-40:]):
            print('FAIL', name)
        print(*lines[-40:], sep='\n')
        return False
    print('PASS', name, flush=True)
    return True


def execute(selected, timeout, times, totals):
    run.LOGS.mkdir(parents=True, exist_ok=True)
    failed = False
    for name, suite in selected.items():
        if suite in SHELLS:
            continue
        start = monotonic()
        if name.startswith(('static_ext4_', 'pie_ext4_')):
            ok = disk.test(name, timeout)
            if not ok and disk.IMAGE.exists():
                subprocess.run(['cp', '--sparse=always', disk.IMAGE, 'build/test.img'])
        else:
            ok = host(name) if suite == 'host' else run.run(name, timeout)
        times[name] = monotonic() - start
        totals[suite] += times[name]
        failed |= not ok
    for shell in SHELLS:
        names = {n.partition('_')[2] for n, suite in selected.items() if suite == shell}
        if names:
            start = monotonic()
            elapsed = {}
            failed |= bool(asyncio.run(console.main(shell, timeout, names, setup(names), elapsed)))
            totals[shell] = monotonic() - start
            times.update({f'{shell}_{n}': t for n, t in elapsed.items() if n in names})
    return int(failed or times.keys() != selected.keys())


def summary(selected, times, totals):
    rows = []
    for name, seconds in sorted(times.items(), key=lambda item: -item[1]):
        suite = selected[name]
        rows.append(f'{seconds:9.3f}s  {suite:7} {name}')
    suites = [f'{s:9.3f}s  {suite}' for suite, s in sorted(totals.items(), key=lambda x: -x[1])]
    header = ['Suite totals', *suites]
    print(*header, 'Slowest 10', *rows[:10], sep='\n')
    Path('build/test-times.txt').write_text('\n'.join([*header, 'Tests', *rows]) + '\n')


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('goal')
    parser.add_argument('cases', nargs='+')
    parser.add_argument('--make')
    parser.add_argument('--timeout', type=int)
    args = parser.parse_args()
    tests = asyncio.run(catalog(args.cases))
    if args.goal == 'list-tests':
        for name, suite in tests.items():
            print(f'{suite:7} {name}' + (' slow' if slow(name) else ''))
        return 0
    names = select(args.goal, tests)
    selected = {n: tests[n] for n in tests if n in names}
    sys.stdout.flush()
    build(args.make, selected)
    if 'n' in os.getenv('MAKEFLAGS', '').split(' ', 1)[0]:
        return 0
    times = {}
    totals = defaultdict(float)
    try:
        return execute(selected, args.timeout, times, totals)
    finally:
        summary(selected, times, totals)


if __name__ == '__main__':
    try:
        sys.exit(main())
    except (subprocess.CalledProcessError, re.error) as error:
        sys.exit(str(error))
