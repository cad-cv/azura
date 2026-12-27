# Power loss and recovery tests for the ext4 journal. record() runs a guest on
# an NBD disk that logs every write and flush, crashed() builds what such a disk
# may hold after losing power, and both e2fsck and the kernel must recover it.
import asyncio
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import random
import struct
import subprocess
import tempfile

import ext4_image
from ext4_image import HAS_64BIT, HAS_CSUM2, HAS_CSUM3, HAS_REVOKE, PAGE
import journal_model
import machine
import run

SYNCED = b'synced '


class Disk:
    """An NBD server for one guest. Completions are delayed and out of order."""

    def __init__(self, image, seed=0):
        self.base, self.data = bytes(image), bytearray(image)
        # ('write', offset, bytes, completed at), ('flush', started, completed at), ('ack', operation)
        self.events, self.random = [], random.Random(seed)
        self.broken = None  # writes from this event on report an error
        self.refused = False
        self.unplug, self.gone = (), False  # kinds of requests that fail once the marker was written

    async def serve(self, reader, writer):
        async def reply(handle, data=b'', error=0):
            writer.write(struct.pack('>IIQ', 0x67446698, error, handle) + data)
            await writer.drain()

        async def handle(kind, handle, offset, length, data):
            if self.random.random() < .3:
                await asyncio.sleep(self.random.uniform(0, .002))
            if kind == 1 and self.broken is not None and len(self.events) >= self.broken:
                self.refused = True
                return await reply(handle, error=5)
            if self.gone and kind in self.unplug:
                return await reply(handle, error=5)
            if kind == 0:
                return await reply(handle, bytes(self.data[offset:offset + length]))
            data[-1] = len(self.events)
            await reply(handle)

        try:
            writer.write(b'NBDMAGICIHAVEOPT' + struct.pack('>H', 1))
            await reader.readexactly(4)
            while True:
                _, option, length = struct.unpack('>QII', await reader.readexactly(16))
                await reader.readexactly(length)
                if option == 7:  # GO: size and flags with FLUSH support
                    head = struct.pack('>QI', 0x3e889045565a9, option)
                    writer.write(head + struct.pack('>II', 3, 12) + struct.pack('>HQH', 0, len(self.data), 5))
                    writer.write(head + struct.pack('>II', 1, 0))
                    break
                writer.write(struct.pack('>QIII', 0x3e889045565a9, option, 0x80000001, 0))
            pending = set()
            while True:
                _, _, kind, cookie, offset, length = struct.unpack('>IHHQQI', await reader.readexactly(28))
                if kind == 2:
                    break
                event = None
                if kind == 1:
                    data = await reader.readexactly(length)
                    self.gone |= bool(self.unplug) and b'UNPLUG NOW' in data
                if kind == 1 and not (self.gone and 1 in self.unplug) and (self.broken is None or len(self.events) < self.broken):
                    self.data[offset:offset + length] = data
                    event = ['write', offset, data, None]
                elif kind == 3:
                    event = ['flush', len(self.events), None]
                if event:
                    self.events.append(event)
                task = asyncio.create_task(handle(kind, cookie, offset, length, event))
                pending.add(task)
                task.add_done_callback(pending.discard)
        except (asyncio.IncompleteReadError, ConnectionError):
            pass
        writer.close()

    def crashed(self, at, rng):
        """The medium after losing power at event at, and the last acknowledged sync."""
        safe = max([e[1] for e in self.events[:at] if e[0] == 'flush' and e[2] is not None and e[2] <= at], default=0)
        image, lost = bytearray(self.base), rng.choice([0, 1, .5, rng.random()])
        for event in self.events[:at]:
            if event[0] != 'write':
                continue
            durable = event[3] is not None and event[3] <= safe
            for i in range(0, len(event[2]), PAGE):
                if durable or rng.random() >= lost:
                    image[event[1] + i:event[1] + i + PAGE] = event[2][i:i + PAGE]
        return image, max([e[1] for e in self.events[:at] if e[0] == 'ack'], default=0)


async def record(kernel, disk, out, timeout, append=None):
    """Run a guest on the disk to its end. Returns its exit status and output."""
    with tempfile.TemporaryDirectory() as tmp:
        server = await asyncio.start_unix_server(disk.serve, f'{tmp}/nbd', limit=1 << 22)
        command = ['qemu-system-aarch64', '-M', 'virt,gic-version=2', '-cpu', 'cortex-a72', '-nic', 'none', '-m', '1G',
                   '-global', 'virtio-mmio.force-legacy=false', '-device', 'virtio-rng-device', '-nographic',
                   '-no-reboot', '-monitor', 'none', '-serial', 'stdio', '-kernel', kernel, '-drive',
                   f'file=nbd:unix:{tmp}/nbd,if=none,format=raw,id=d0', '-device', 'virtio-blk-device,drive=d0']
        proc = await asyncio.create_subprocess_exec(
            *machine.command(command), *(['-append', append] if append else []), stdin=asyncio.subprocess.DEVNULL,
            stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.STDOUT)
        output = b''

        async def listen():
            nonlocal output
            async for line in proc.stdout:
                output += line
                # sync() has no way to report an error.
                if line.startswith(SYNCED) and not disk.refused:
                    disk.events.append(['ack', int(line[len(SYNCED):])])
            return await proc.wait()

        try:
            status = await asyncio.wait_for(listen(), timeout)
        except asyncio.TimeoutError:
            status = None
        finally:
            if proc.returncode is None:
                proc.kill()
                await proc.communicate()
            out.write(output)
            out.flush()
            server.close()
        return run.verdict(status, output[-64:]), output.replace(b'\r', b'').decode(errors='replace')


def fsck(path, *options):
    done = subprocess.run(['e2fsck', *options, path], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          env=dict(os.environ, LC_ALL='C'))
    return done.returncode, done.stdout.decode(errors='replace')


def repaired(path):
    """Replay with e2fsck. Only deleted inodes may be left to clean up."""
    status, text = fsck(path, '-p', '-E', 'journal_only')
    if status:
        raise ValueError(f'e2fsck replay: {text}')
    status, text = fsck(path, '-p')
    if status > 1:
        raise ValueError(f'e2fsck orphans: {text}')
    strict(path)


def strict(path):
    status, text = fsck(path, '-fn')
    if status:
        raise ValueError(f'e2fsck complaint: {text}')


def survivors(model, image, acknowledged):
    found = model.match(ext4_image.Volume(image).tree('t'), acknowledged)
    if found is None:
        raise ValueError(f'tree matches no state from operation {acknowledged} on')
    return found


async def boot(name, image, path, out, timeout, seed):
    """Let the kernel replay an image. Returns the recording of that boot."""
    disk = Disk(image, seed)
    status, text = await record(f'build/ktest/{name}.elf', disk, out, timeout, 'check loglevel=7')
    path.write_bytes(disk.data)
    if status != 0 or f'TEST_PASS {name}' not in text.splitlines():
        raise ValueError(f'recovery boot, guest={status}')
    return disk, text


def fresh(path, out, *options):
    """A small new volume. Later options win."""
    path.write_bytes(b'')
    os.truncate(path, 48 << 20)
    # The smallest journal wraps many times.
    subprocess.run(['mkfs.ext4', '-qF', '-b4096', '-O', 'has_journal,^metadata_csum,^64bit,extent,flex_bg',
                    *options, path], check=True, stdout=out, stderr=out)


FORMATS = [HAS_REVOKE, HAS_REVOKE | HAS_64BIT, HAS_REVOKE | HAS_CSUM2, HAS_REVOKE | HAS_CSUM3,
           HAS_REVOKE | HAS_CSUM2 | HAS_64BIT, HAS_REVOKE | HAS_CSUM3 | HAS_64BIT]


def foreign(name, out, timeout, folder, rng):
    """Replay hand-made logs of every format with both implementations."""
    path = folder / 'log'
    # An older volume that gets its journal later, as make add-journal does it.
    fresh(path, out, '-O', '^has_journal')
    subprocess.run(['scripts/add-journal.sh', path], check=True, stdout=out, stderr=out)
    empty = path.read_bytes()
    for incompat in FORMATS:
        image = bytearray(empty)
        log = ext4_image.Log(image, incompat, rng.choice([1, 1010, 1020, 1023]), rng.choice([1, 77, 0x7ffffffa]))
        # These blocks are free, so nothing but the log cares about them.
        home, revoked = range(11000, 11100), {}
        assert not set(home) & set(log.places)
        want = {n: bytes(image[n * PAGE:(n + 1) * PAGE]) for n in home}
        history = []
        for _ in range(rng.randint(3, 9)):
            blocks = {n: rng.randbytes(PAGE) for n in rng.sample(home, rng.randint(1, 60))}
            for n in list(blocks)[::5]:
                blocks[n] = ext4_image.MAGIC.to_bytes(4, 'big') + blocks[n][4:]
            revokes = rng.sample(home, rng.choice([0, 3, 30]))
            history.append((log.tid, blocks))
            revoked.update((n, log.tid) for n in revokes)
            log.write(blocks, revokes)
        for tid, blocks in history:
            want.update((n, data) for n, data in blocks.items() if tid > revoked.get(n, 0))
        # A last transaction that never committed counts for nothing.
        ending = rng.choice(['clean', 'cut'] + ['damaged'] * bool(log.sums))
        if ending != 'clean':
            log.write({n: rng.randbytes(PAGE) for n in home[:20]}, home[20:40], ending != 'cut', rng.randrange(256))
        note = f'format {incompat:#x}, {len(history)} transactions, {ending} end'
        out.write(note.encode() + b'\n')

        def compare(data, who):
            bad = [n for n in home if data[n * PAGE:(n + 1) * PAGE] != want[n]]
            if bad:
                raise ValueError(f'{who} replayed {note} wrongly, blocks {bad[:9]}')

        path.write_bytes(image)
        repaired(path)
        compare(path.read_bytes(), 'e2fsck')
        disk, text = asyncio.run(boot(name, image, path, out, timeout, 0))
        strict(path)
        compare(disk.data, 'the kernel')
        if f'transactions={len(history)} ' not in text:
            raise ValueError(f'{note}: expected a recovery message')


def unplug(name, out, timeout, folder):
    """A disk that vanishes, then one that only stops to flush."""
    path = folder / 'image'
    for kinds in ((0, 1, 3), (3,)):
        fresh(path, out, '-Jsize=4')
        disk = Disk(path.read_bytes())
        disk.unplug = kinds
        status, text = asyncio.run(record(f'build/ktest/{name}.elf', disk, out, timeout))
        if status != 0 or f'TEST_PASS {name}' not in text.splitlines() or 'now read-only' not in text:
            raise ValueError(f'failing requests {kinds}, guest={status}')
        path.write_bytes(disk.data)
        repaired(path)


def recover(name, out, timeout, folder):
    """One recorded run, then many simulated power losses in it."""
    seed = int(os.environ.get('SEED', random.randrange(1 << 30)))
    points, boots, count = (int(os.environ.get(k, v)) for k, v in (('POINTS', 60), ('BOOTS', 6), ('OPS', 1500)))
    note = f'SEED={seed} POINTS={points} BOOTS={boots} OPS={count}'
    out.write(note.encode() + b'\n')
    model, rng, image = journal_model.Model(seed, count), random.Random(seed), folder / 'image'
    root = folder / 'root'
    for path in ('t', 'noise', 'tmp', 'dev', 'proc'):
        (root / path).mkdir(parents=True)
    (root / 'script').write_text(''.join(line + '\n' for line in model.lines))
    foreign(name, out, timeout, folder, rng)
    fresh(image, out, '-Jsize=4', '-d', root)
    data, incompat = bytearray(image.read_bytes()), rng.choice(FORMATS)
    ext4_image.Log(data, incompat & ~HAS_REVOKE, 0)  # mkfs leaves that flag to the kernel
    note += f' format={incompat:#x}'
    start = bytes(data)
    disk = Disk(start, seed)
    status, text = asyncio.run(record(f'build/ktest/{name}.elf', disk, out, timeout))
    if status != 0 or f'TEST_PASS {name}' not in text.splitlines() or 'script done' not in text:
        raise ValueError(f'workload, guest={status}, {note}')
    image.write_bytes(disk.data)
    strict(image)
    if survivors(model, disk.data, len(model.lines)) != len(model.lines):
        raise ValueError('final state')
    if b'journal_incompat_revoke' not in subprocess.run(
            ['dumpe2fs', '-h', image], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL).stdout:
        raise ValueError('missing revoke flag')

    def check(i, disk, at, chance):
        data, acknowledged = disk.crashed(at, chance)
        path = folder / f'crash{i}'
        path.write_bytes(data)
        try:
            repaired(path)
            found = survivors(model, path.read_bytes(), acknowledged)
        except ValueError as error:
            keep = Path(out.name).with_suffix('.crash')
            keep.write_bytes(data)
            raise ValueError(f'power loss at event {at} of {len(disk.events)}: {error}, {note}, image {keep}') from None
        finally:
            path.unlink()
        return data if i < boots else None, acknowledged, found  # 48 MiB each

    jobs = [(i, disk, rng.randrange(1, len(disk.events) + 1), random.Random(rng.random())) for i in range(points)]
    with ThreadPoolExecutor(4) as pool:
        results = list(pool.map(lambda job: check(*job), jobs))
    out.write(f'{points} power losses in {len(disk.events)} events, '
              f'{sum(found > ack for _, ack, found in results)} beyond the last sync\n'.encode())
    # A disk that starts to refuse writes ends the mount, but not the volume.
    disk = Disk(start, seed)
    disk.broken = rng.randrange(20, 1000)
    status, text = asyncio.run(record(f'build/ktest/{name}.elf', disk, out, timeout))
    if status is None or 'now read-only' not in text:
        raise ValueError(f'write errors from event {disk.broken} on, guest={status}, {note}')
    check(points, disk, len(disk.events), random.Random(0))
    for i, (data, acknowledged, found) in enumerate(results[:boots]):
        try:
            second, _ = asyncio.run(boot(name, data, image, out, timeout, i))
            strict(image)
            if survivors(model, image.read_bytes(), acknowledged) != found:
                raise ValueError('kernel and e2fsck recovered different states')
            # Lose power again while recovering.
            for j in range(4):
                check(i, second, rng.randrange(1, len(second.events) + 1), random.Random(rng.random()))
        except ValueError as error:
            raise ValueError(f'boot {i}, power loss at event {jobs[i][2]}: {error}, {note}') from None
