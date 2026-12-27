# Fuzz the ext4 allocator and extent trees on the host: tests/extents/fuzz.c
# with the kernel's own source, on images of mkfs.ext4, checked by e2fsck.
# Usage: extents.py [--steps N] [--seed N] [--mutants] [--only NAME]
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time

SOURCES = ('ext4_tree', 'ext4_extent', 'ext4_group', 'ext4_alloc')
PLAIN = '^has_journal,^metadata_csum,extent,flex_bg,^orphan_file,^resize_inode,uninit_bg'
# name: size in blocks, mkfs options, window in blocks, steps in percent, group of the files
VOLUMES = {
    'plain': (131072, ['-O', PLAIN + ',^64bit'], 12000, 15, 0),
    'wide': (131072, ['-O', PLAIN + ',64bit'], 4000, 100, 1),
    'long': (2 << 20, ['-O', PLAIN + ',64bit'], 200000, 10, 3),
    'deep': (262144, ['-O', PLAIN + ',64bit'], 60000, 10, 2),
    'groups': (40000, ['-g1024', '-O', PLAIN + ',^64bit'], 6000, 100, 3),
    'full': (6000, ['-g1024', '-O', PLAIN + ',^flex_bg,^64bit'], 4000, 100, 1),
    'tight': (2500, ['-g256', '-N64', '-O', PLAIN + ',64bit,^flex_bg'], 1500, 100, 0),
    'many': (1100 * 256, ['-g256', '-N200000', '-O', PLAIN + ',64bit,^flex_bg'], 120000, 100, 900),
    'resize': (131072, ['-O', PLAIN.replace('^resize', 'resize') + ',^64bit'], 3000, 50, 1),
    'meta': (5 << 20, ['-O', PLAIN + ',64bit,meta_bg'], 9000, 50, 127),
    'super2': (9 * 32768, ['-O', PLAIN + ',^64bit,sparse_super2'], 4000, 50, 3),
    'huge': (5 << 30, ['-i1048576', '-O', PLAIN + ',64bit'], 6000, 30, 140000),
    'hugemeta': (15 << 30, ['-i1048576', '-O', PLAIN + ',64bit,meta_bg'], 6000, 30, 400000),
}
# Bugs to plant: file, text, replacement and maybe the volume that is made for
# it. Every one of them has to be found.
MUTANTS = {
    'parent key': ('ext4_tree', '    put32(up, key(p->node[level], 1));\n', ''),
    'dirty parent': ('ext4_tree', 'p->dirty[level - 1] = true;\n    if', 'if'),
    'sectors': ('ext4_tree', '  n->ext->sectors -= 8;\n  int err = ext_free_meta(id);', '  int err = ext_free_meta(id);'),
    'run length': ('ext4_tree', '32768u - b.unwritten', '40000u - b.unwritten', 'long'),
    'leaked data': ('ext4_extent', '    ext_free(false, false, r.start, r.len);\n    return err;', '    return err;', 'tight'),
    'free first': ('ext4_tree', '''  tree_release(p);
  int err = 0;
  for (unsigned i = 0; i < count && !err; i++)
    err = ext_free_meta(gone[i]);
''', '''  tree_release(p);
  int err = 0;
  for (unsigned i = 0; i < count && !err; i++)
    err = ext_free(false, false, gone[i], 1);
'''),
    'revoke': ('ext4_extent', 'i < start + (high - low)', 'i < start + (high - low) / 2', 'wide'),
    'upper half': ('ext4.h', '  put16(e + 6, block >> 32);\n', '  put16(e + 6, 0);\n', 'huge'),
    'held blocks': ('ext4_alloc', 'bits |= journal_held(held + i / 64 * 64);', ';', 'tight'),
    'full group': ('ext4_alloc', '  if (!take)\n    group_full(ino, group, false);\n', '', 'many'),
    'blank group': ('ext4_group', '  mark(map, limit, PAGE_SIZE * 8);\n', '', 'groups'),
}
LOCAL = Path(__file__).resolve().parent.parent


def build(work, kernel):
    out = work / 'fuzz'
    arch = 'x86_64' if os.uname().machine == 'x86_64' else 'arm64'
    done = subprocess.run(
        ['clang', '-O2', '-g', '-ffreestanding', '-Wall', '-Wextra', '-fsanitize=address,undefined',
         '-fno-sanitize-recover=undefined', f'-I{LOCAL}/tests/extents', f'-I{kernel}',
         f'-I{LOCAL}/include', f'-I{LOCAL}/arch/{arch}/include',
         *[str(kernel / f'{name}.c') for name in SOURCES], str(LOCAL / 'tests/extents/volume.c'),
         str(LOCAL / 'tests/extents/fuzz.c'), '-o', str(out)], capture_output=True, text=True)
    if done.returncode:
        raise ValueError(done.stderr[-3000:])
    return out


def run(fuzz, work, name, seed, steps, *more, quiet=False):
    size, options, window, percent, group = VOLUMES[name]
    image = work / f'{name}.img'
    start = time.monotonic()
    image.unlink(missing_ok=True)
    try:
        subprocess.run(['mkfs.ext4', '-qF', '-b4096', '-E', 'lazy_itable_init=1,root_owner=0:0', *options, image, str(size)],
                       check=True, capture_output=True)
        done = subprocess.run([fuzz, image, str(seed), str(max(steps * percent // 100, 1)), str(window), str(group), *more],
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace')
        if done.returncode or 'done' not in done.stdout.splitlines():
            return f'{name} seed {seed}: {done.stdout[:3000]}'
        script = ''.join(f'link <{ino}> f{ino}\n' for ino in re.findall(r'^inode (\d+)', done.stdout, re.M))
        subprocess.run(['debugfs', '-w', '-f', '-', image], input=script, check=True, capture_output=True, text=True)
        check = subprocess.run(['e2fsck', '-fn', image], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                               env=dict(os.environ, LC_ALL='C'))
        lines = [line for line in check.stdout.splitlines() if line and not line.startswith(('e2fsck ', 'Pass ', f'{image}: '))]
        if not quiet:
            print(f'{name} seed {seed}:', done.stdout.splitlines()[-2], f'{time.monotonic() - start:.1f} s', flush=True)
        # A tree that random inserts left half full is valid, e2fsck only offers to repack it.
        remarks = [re.search(r'node (\d+).*could be (\w+)', line) for line in lines]
        for ino, what in {m.groups() for m in remarks if m}:
            if not quiet:
                print(f'  {what}:', re.search(rf'^file {ino} .*', done.stdout, re.M)[0], flush=True)
        lines = [line for line, m in zip(lines, remarks) if not m]
        if check.returncode or lines:
            return f'{name} seed {seed}: e2fsck {check.returncode}: ' + '\n'.join(lines[:12])
    finally:
        image.unlink(missing_ok=True)
    return None


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--steps', type=int, default=1200)
    parser.add_argument('--seed', type=int, default=1)
    parser.add_argument('--seeds', type=int, default=1)
    parser.add_argument('--only', choices=VOLUMES)
    parser.add_argument('--mutants', action='store_true', help='plant bugs, each must be found')
    parser.add_argument('--capacity', action='store_true', help='count runs in random order until a tree is full')
    args = parser.parse_args()
    names = [args.only] if args.only else list(VOLUMES)
    failed = False
    # Sparse images of up to 60 TB need tmpfs.
    with tempfile.TemporaryDirectory(dir='/dev/shm') as tmp:
        work = Path(tmp)
        if args.mutants:
            for title, (file, old, new, *where) in MUTANTS.items():
                kernel = work / 'kernel'
                shutil.copytree(LOCAL / 'kernel', kernel, dirs_exist_ok=True)
                source = kernel / (file if '.' in file else file + '.c')
                text = source.read_text()
                if text.count(old) != 1:
                    raise ValueError(f'{title}: the source changed')
                source.write_text(text.replace(old, new))
                fuzz = build(work, kernel)
                found = next(filter(None, (run(fuzz, work, name, seed, args.steps, quiet=True) for seed in range(args.seed, args.seed + 6)
                                          for name in where or ['full', 'wide', 'groups'])), None)
                print(f'{title}:', 'found, ' + next((line for line in found.splitlines() if line.startswith('step ')), found)[:200] if found else 'MISSED', flush=True)
                failed |= not found
        else:
            fuzz = build(work, LOCAL / 'kernel')
            if args.capacity:
                print(run(fuzz, work, 'long', args.seed, 100000000, 'capacity'))
                return
            for seed in range(args.seed, args.seed + args.seeds):
                for name in names:
                    error = run(fuzz, work, name, seed, args.steps)
                    if error:
                        print('FAIL', error, flush=True)
                        failed = True
    if failed:
        sys.exit(1)
    print('PASS ext4_extents')


if __name__ == '__main__':
    main()
