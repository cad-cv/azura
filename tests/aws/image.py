"""Boot copies of the EC2 image as Nitro would: UEFI, an NVMe disk larger than
the image, ENA, and a fake metadata service. The guest's network ends in QEMU
(restrict=on), it can never reach the metadata service of a real host.
Usage: image.py build/aws.img [login] [power] [table]; login needs an ssh client,
power=N kills the guest N times while its root grows."""
import atexit
import os
from pathlib import Path
import random
import select
import shutil
import signal
import socket
import subprocess as sp
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import machine

HERE = Path(__file__).resolve().parent
START = '[instance] SSH host key'


NVME = '-device', 'nvme,drive=d0,serial=vol1,bootindex=0'


class Guest:
    running = []

    def __init__(self, work, disk, instance='i-1', key=None, memory='2G', services=True, drive=NVME):
        self.dir = Path(tempfile.mkdtemp(dir=work))
        (self.dir / 'instance-id').write_text(instance)
        (self.dir / 'hostname').write_text('ip-10-0-0-1.internal')
        if key:
            (self.dir / 'openssh-key').write_text(Path(f'{key}.pub').read_text())
        with socket.create_server(('127.0.0.1', 0)) as free:
            self.port = free.getsockname()[1]
        self.ena = sp.Popen([HERE.parents[1] / 'build/aws/enadev', self.dir / 'v', self.dir / 'a', self.dir / 'b', 'llq'], stdout=sp.PIPE)
        self.ena.stdout.readline()
        forward = f',guestfwd=tcp:169.254.169.254:80-cmd:{sys.executable} -I {HERE}/fake_imds.py {self.dir}' if services else ''
        self.qemu = sp.Popen([
            machine.QEMU, '-M', 'q35,accel=kvm,memory-backend=m0', '-cpu', 'host', '-smp', '4', '-m', memory,
            '-object', f'memory-backend-memfd,id=m0,size={memory},share=on', '-nic', 'none', '-vga', 'none',
            '-display', 'none', '-serial', 'stdio', '-monitor', 'none', *machine.firmware(),
            '-drive', f'file={disk},if=none,format=raw,id=d0,discard=unmap', *drive,
            '-netdev', f'user,id=u0,net=169.254.0.0/16,restrict=on,hostfwd=tcp:127.0.0.1:{self.port}-:22{forward}',
            '-netdev', f'dgram,id=n0,local.type=unix,local.path={self.dir}/b,remote.type=unix,remote.path={self.dir}/a',
            '-netdev', 'hubport,hubid=0,id=h0,netdev=u0', '-netdev', 'hubport,hubid=0,id=h1,netdev=n0',
            '-device', '{"driver":"vfio-user-pci","socket":{"type":"unix","path":"%s/v"}}' % self.dir],
            stdin=sp.PIPE, stdout=sp.PIPE, stderr=sp.STDOUT)
        self.start, self.text = time.time(), ''
        Guest.running += [self.qemu, self.ena]

    def until(self, mark, timeout=90):
        end = time.time() + timeout
        while mark not in self.text:
            if not select.select([self.qemu.stdout], [], [], max(0, end - time.time()))[0]:
                raise SystemExit(f'{self.text[-5000:]}\nFAIL no "{mark}" in {timeout} s')
            data = os.read(self.qemu.stdout.fileno(), 65536)
            if not data:
                raise SystemExit(f'{self.text[-5000:]}\nFAIL the guest ended')
            self.text += data.decode(errors='replace').replace('\r', '')
        return time.time() - self.start

    def drain(self):
        while select.select([self.qemu.stdout], [], [], 0)[0] and (data := os.read(self.qemu.stdout.fileno(), 65536)):
            self.text += data.decode(errors='replace').replace('\r', '')

    def ssh(self, key, command, known='/dev/null', options=(), **kw):
        return sp.run(['ssh', '-F', 'none', '-i', key, '-p', str(self.port), '-o', 'IdentitiesOnly=yes', '-o', 'BatchMode=yes',
                       '-o', 'IdentityAgent=none', '-o', f'UserKnownHostsFile={known}', '-o', 'StrictHostKeyChecking=accept-new',
                       '-o', 'HostKeyAlias=guest', '-o', 'ConnectTimeout=10', '-o', 'LogLevel=ERROR', *options, 'root@127.0.0.1', command],
                      capture_output=True, text=True, timeout=120, **kw)

    def wait_ssh(self, key):
        for _ in range(100):
            if not (done := self.ssh(key, 'true')).returncode:
                return time.time() - self.start
            time.sleep(.5)
        self.drain()
        raise SystemExit(f'{self.text[-5000:]}\nFAIL ssh: {done.stderr}')

    def stop(self, key=None):
        if key:
            self.ssh(key, 'poweroff')
            self.qemu.wait(60)
        self.qemu.kill()
        self.ena.kill()
        self.qemu.wait()
        self.ena.wait()
        self.drain()
        shutil.rmtree(self.dir)


def check(condition, what, detail=''):
    if not condition:
        raise SystemExit(f'FAIL {what}\n{detail}')
    print('PASS', what, flush=True)


def root_of(disk):
    """Where the root starts, in bytes, and how many blocks it and its partition have."""
    dump = sp.run(['sfdisk', '-d', disk], capture_output=True, text=True).stdout.splitlines()[-1]
    start, size = (int(dump.split(f'{name}=')[1].split(',')[0]) for name in ('start', 'size'))
    with open(disk, 'rb') as f:
        f.seek(start * 512 + 1024)
        block = f.read(1024)
    low, high = (int.from_bytes(block[at:at + 4], 'little') for at in (4, 336))
    return start * 512, low | (high << 32 if block[96] & 128 else 0), size // 8


def tables(disk):
    done = sp.run(['sfdisk', '--verify', disk], capture_output=True, text=True)
    if done.returncode or 'No errors detected' not in done.stdout or 'orrupt' in done.stderr:
        raise SystemExit(f'FAIL table {done.stdout}{done.stderr}')


def fsck(disk):
    """Both tables and the root of a disk that no guest uses. Returns its sizes in blocks."""
    tables(disk)
    start, blocks, size = root_of(disk)
    done = sp.run(['e2fsck', '-fn', f'{disk}?offset={start}'], capture_output=True, text=True)
    if done.returncode:
        raise SystemExit(f'FAIL e2fsck {done.stdout}{done.stderr}')
    return blocks, size


def larger(image, disk, size):
    sp.run(['cp', '--sparse=always', image, disk], check=True)
    os.truncate(disk, size)


def login(image, work):
    keys = [work / 'a', work / 'b']
    for key in keys:
        sp.run(['ssh-keygen', '-q', '-t', 'ed25519', '-N', '', '-C', '', '-f', key], check=True)
    disk, known = work / 'disk.img', work / 'known'
    larger(image, disk, 40 << 30)
    guest = Guest(work, disk, key=keys[0])
    print(f'root after {guest.until("[ext4] root="):.1f} s, host keys after {guest.until(START):.1f} s, login after {guest.wait_ssh(keys[0]):.1f} s')
    out = guest.ssh(keys[0], 'df -k / | tail -1; cat /proc/net/dev /proc/interrupts; id -un; hostname', known)
    root = int(out.stdout.split()[1])
    check(root > 38 << 20 and 'root' in out.stdout.split() and 'ip-10-0-0-1' in out.stdout, 'login, name and size of the root', out)
    refused = guest.ssh(keys[1], 'true')
    check('Permission denied (publickey)' in refused.stderr, 'another key and passwords are refused', refused)
    done = guest.ssh(keys[0], 'cat >/data; sync; md5sum /data', known, input='0123456789abcdef' * (1 << 20))
    copy = guest.ssh(keys[0], 'cat /data | wc -c; seq 100000 | md5sum')
    check(not done.returncode and copy.stdout.startswith('16777216\n'), '16 MiB through ssh', (done, copy))
    log = (guest.dir / 'log').read_text()
    check(' 401' not in log and 'PUT /latest/api/token 200' in log, 'metadata only with a token', log)
    guest.stop(keys[0])
    blocks, size = fsck(disk)
    check(size * 4096 > (40 << 30) - (70 << 20) and size - blocks < 32768, 'table and file system after growth', (blocks, size))

    guest = Guest(work, disk, key=keys[0])
    print(f'second boot, login after {guest.wait_ssh(keys[0]):.1f} s')
    same = guest.ssh(keys[0], 'md5sum </data', known)
    guest.drain()
    check(same.returncode == 0 and same.stdout[:32] == done.stdout[:32], 'same host key and data after a reboot', same)
    check('[grow]' not in guest.text and START not in guest.text, 'nothing left to grow')
    guest.stop(keys[0])

    guest = Guest(work, disk, instance='i-2', key=keys[1])
    guest.wait_ssh(keys[1])
    check(guest.ssh(keys[1], 'true', known).returncode, 'a new instance has other host keys')
    check(guest.ssh(keys[0], 'true').returncode, 'and only its own login key')
    guest.stop(keys[1])

    guest = Guest(work, disk, instance='i-2', services=False)
    print(f'without a metadata service, login after {guest.wait_ssh(keys[1]):.1f} s')
    guest.stop(keys[1])
    fsck(disk)


def power(image, work, count):
    """Kill the guest at random moments from the first line of the growth on."""
    rng, disk, hits = random.Random(1), work / 'power.img', 0
    for i in range(count):
        larger(image, disk, rng.choice((3, 20, 200)) << 30)
        for kill in range(3):
            guest = Guest(work, disk)
            guest.until('[init] checking' if kill else '[grow]')
            time.sleep(rng.random() ** 2 * 1.5)
            guest.drain()
            hits += '[ext4] root=' not in guest.text
            guest.stop()
        guest = Guest(work, disk)
        guest.until('[ext4] root=')
        time.sleep(3)
        guest.stop()
        blocks, size = replayed(disk)
        if size - blocks >= 32768:
            raise SystemExit(f'FAIL run {i}: {blocks} of {size} blocks')
    check(hits, f'{count} disks, {hits} power failures before the root was mounted')


def replayed(disk):
    """The same for a guest that was killed, on a copy because this uses the
    journal. e2fsck then needs a file that starts with the root."""
    tables(disk)
    copy = f'{disk}.copy'
    start, blocks, size = root_of(disk)
    sp.run(['cp', '--sparse=always', disk, copy], check=True)
    sp.run(['fallocate', '-c', '-o', '0', '-l', str(start), copy], check=True)
    for options in ('-p', '-fn'):
        done = sp.run(['e2fsck', options, copy], capture_output=True, text=True)
        if done.returncode > (options == '-p'):
            raise SystemExit(f'FAIL e2fsck {options} {done.stdout}{done.stderr}')
    os.unlink(copy)
    return blocks, size


def table(image, work):
    """Damage either copy of the table, as a write that was cut off does. EDK2
    repairs that by itself, but does not look at the disk if QEMU has the kernel."""
    disk = work / 'table.img'
    larger(image, disk, 3 << 30)
    uuid = sp.run(['sfdisk', '--part-uuid', disk, '2'], capture_output=True, text=True, check=True).stdout.strip()

    def boot():
        guest = Guest(work, disk, drive=('-device', 'nvme,drive=d0,serial=vol1', '-kernel', 'build/kernel.efi', '-append', f'root=PARTUUID={uuid} growroot loglevel=7'))
        guest.until('[ext4] root=')
        guest.stop()
        try:
            tables(disk)
        except SystemExit:
            print(guest.text)
            raise
        return guest.text

    check('[grow] writing' in boot(), 'first boot')
    check('[grow]' not in boot(), 'second boot leaves the tables alone')
    size = os.path.getsize(disk)
    for name, at in (('first', 1024 + 128 + 40), ('second', size - 512 + 72)):
        with open(disk, 'r+b') as f:
            f.seek(at)
            f.write(b'\x55\x66')
        text = boot()
        check('[grow] writing' in text, f'boots with a damaged {name} table and repairs it', text)
        check(name == 'second' or 'using its copy' in text, 'the kernel took the other copy', text)


if __name__ == '__main__':
    atexit.register(lambda: [p.kill() for p in Guest.running])
    signal.signal(signal.SIGTERM, lambda *_: sys.exit('FAIL stopped'))
    sys.stdout.reconfigure(line_buffering=True)
    with tempfile.TemporaryDirectory(dir=os.environ.get('WORK', 'build')) as tmp:
        tmp = Path(tmp)
        for step in sys.argv[2:] or ['login', 'table', 'power=3']:
            name, _, count = step.partition('=')
            {'login': login, 'table': table, 'power': lambda i, w: power(i, w, int(count or 3))}[name](sys.argv[1], tmp)
