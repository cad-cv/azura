# Large machines. cpus: 64 CPUs that all run tasks. ram: 1 TiB in one piece and
# 12 TiB in NUMA nodes, which the host only backs where the guest writes.
from pathlib import Path
import re
import sys
import tempfile
import time

from guest import Guest, disk, finish, root

CPUS = 64  # KVM gave up beyond 128 on a nested host


def cpus(image):
    with Guest(*disk(image), cpus=CPUS, memory='4G', patience=120) as g:
        assert f'smp: {CPUS} CPUs online' in g.read()
        assert f'\n{CPUS}\n' in g.command('nproc')
        assert f'\n{CPUS}\n' in g.command('grep -c ^processor /proc/cpuinfo')
        assert g.command('cat /proc/stat').count('\ncpu') == CPUS + 1
        assert f'allcpus ok, {CPUS}\n' in g.command('allcpus')
        g.off()


def ram(image):
    one = ['-object', 'memory-backend-ram,id=m0,size=1T,reserve=off']
    nodes = [arg for i in range(2) for arg in ('-object', f'memory-backend-ram,id=m{i},size=6T,reserve=off',
                                               '-numa', f'node,nodeid={i},memdev=m{i},cpus={i}')]
    for tib, board, extra in ((1, 'q35,memory-backend=m0', one), (12, 'q35', nodes)):
        with Guest(*disk(image), *extra, board=board, memory=f'{tib}T') as g:
            assert 'ext4 root rw' in g.read()
            total = int(re.search(r'MemTotal: +(\d+) kB', g.command('cat /proc/meminfo'))[1])
            assert (tib << 30) * .99 < total <= tib << 30, f'{total} kB of {tib} TiB'
            out = g.command('dd if=/dev/urandom of=/tmp/a bs=65536 count=1000 2>/dev/null; cp /tmp/a /tmp/b; cmp /tmp/a /tmp/b && echo same')
            assert '\nsame\n' in out
            g.off()


def main(name):
    start = time.monotonic()
    with tempfile.TemporaryDirectory() as tmp:
        {'cpus': cpus, 'ram': ram}[name](root(Path(tmp) / 'root.img', 'build/aws/allcpus'))
    finish('aws_' + name, start)


if __name__ == '__main__':
    sys.exit(main(sys.argv[1]))
