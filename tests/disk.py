# Opt-in headless virtio-blk tests. Build a private image and require
# read-only e2fsck success after every guest, including the reboot.
import asyncio
import os
import random
import re
from pathlib import Path
import shutil
import subprocess
import tempfile
import deep
import journal as recovery
import machine
import run

# In memory: a busy host disk made single writes take seconds. The image of a
# failed test is saved as build/test.img.
_ram = tempfile.TemporaryDirectory(prefix='azura-', dir='/dev/shm' if os.access('/dev/shm', os.W_OK) else 'build')
IMAGE = Path(_ram.name) / 'test.img'
# Cases that depend on a volume without a journal. JOURNAL=0 or 1 overrides.
PLAIN = ('_crash', '_reject')


def journaled(name):
    return os.environ.get('JOURNAL', '0' if name.endswith(PLAIN) else '1') == '1'


def fixture(root):
    data = bytes((i * 37 + i // 256) % 256 for i in range(128 * 1024))
    h = 2166136261
    for b in data:
        h = (h ^ b) * 16777619 & 0xffffffff
    (root / 'manifest').write_text(str(h))
    (root / 'data').write_bytes(data)
    os.utime(root / 'data', ns=(1700000000123456789,) * 2)
    (root / 'hard').hardlink_to(root / 'data')
    (root / 'fast').symlink_to('data')
    (root / 'slow').symlink_to('./' * 40 + 'data')
    with (root / 'sparse').open('wb') as f:
        f.seek(5 << 30)
        f.write(b'end')
    with (root / 'fragmented').open('wb') as f:
        for i in range(700):
            f.seek(i * 8192)
            f.write(bytes([i % 255 + 1]))
    directory = root / 'many'
    directory.mkdir()
    for i in range(10000):
        (directory / str(i)).touch()


# ACLs as Linux tools write them.
def foreign(root, host):
    (root / 'foreign').write_text('text')
    (root / 'foreign').chmod(0o640)
    (root / 'foreigndir').mkdir()
    (root / 'foreigndir').chmod(0o777)
    if host('setfacl', '-m', 'u:4321:rw', root / 'foreign') or host(
            'setfacl', '-d', '-m', 'u:4321:rwx,g::rx,o::rx', root / 'foreigndir'):
        raise ValueError('setfacl')


# What the guest left, as debugfs decodes it: tag, permission and ID, or the
# capability bytes.
def attributes(name):
    if name.endswith('_acl'):
        path, key = '/masked', 'system.posix_acl_access'
        none = '00 00 00 00'
        want = ('02 00 00 00 01 00 06 00 ' + none + ' 02 00 07 00 e8 03 00 00 04 00 04 00 ' + none +
                ' 10 00 04 00 ' + none + ' 20 00 00 00 ' + none)
    else:
        path, key, want = '/full', 'security.capability', '01 00 00 02 00 24 00 00' + ' 00' * 12
    with tempfile.NamedTemporaryFile(dir='build') as f:
        subprocess.run(['debugfs', '-R', f'ea_get -f {f.name} {path} {key}', IMAGE],
                       check=True, capture_output=True)
        found = Path(f.name).read_bytes().hex(' ')
    if found != want:
        raise ValueError(f'{path} {key}: {found}')


async def crash(command, out, timeout, mark=b'overwrite loop', delay=.012):
    proc = await asyncio.create_subprocess_exec(
        *machine.command(command), stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.PIPE,
        stderr=asyncio.subprocess.STDOUT)
    try:
        output = await asyncio.wait_for(proc.stdout.readuntil(mark), timeout)
        out.write(output)
        await asyncio.sleep(delay)
    except (asyncio.TimeoutError, asyncio.IncompleteReadError):
        return False
    finally:
        if proc.returncode is None:
            proc.kill()
        out.write((await proc.communicate())[0])
    return proc.returncode == -9


# Kill the guest at a random point, repeatedly on the same volume. Every
# record it acknowledged after fsync must be readable on the next boot.
async def durable(command, out, timeout):
    proc = await asyncio.create_subprocess_exec(
        *machine.command(command), stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.PIPE,
        stderr=asyncio.subprocess.STDOUT)
    output = b''
    try:
        output = await asyncio.wait_for(proc.stdout.readuntil(b'synced '), timeout)
        output += await asyncio.wait_for(proc.stdout.readuntil(b'\n'), timeout)
        await asyncio.sleep(random.uniform(0, .3))
    except asyncio.IncompleteReadError as error:
        output += error.partial
        raise ValueError('guest stopped early') from None
    except asyncio.TimeoutError:
        raise ValueError('timeout') from None
    finally:
        if proc.returncode is None:
            proc.kill()
        output += (await proc.communicate())[0]
        out.write(output)
    if proc.returncode != -9:
        raise ValueError('guest stopped early')
    return int(re.findall(rb'synced (\d+) ', output)[-1])


def test(name, timeout):
    if name.endswith('_remount'):
        timeout *= 1.5  # hundreds of syncs, slow on a busy host
    log = run.LOGS / (name + '.log')
    journal = 'has_journal' if journaled(name) else '^has_journal'
    command = ['qemu-system-aarch64', '-M', 'virt,gic-version=2', '-cpu', 'cortex-a72', '-nic', 'none',
               '-m', '1G', '-global', 'virtio-mmio.force-legacy=false', '-device',
               'virtio-rng-device', '-nographic', '-no-reboot', '-monitor', 'none',
               '-serial', 'stdio', '-kernel', f'build/ktest/{name}.elf', '-drive',
               f'file={IMAGE},if=none,format=raw,id=d0', '-device', 'virtio-blk-device,drive=d0']
    if name.endswith('_irq'):
        command[-3] += ',throttling.iops-read=4'
    if name.endswith('_error'):
        cfg = run.LOGS / 'error.conf'
        cfg.write_text('[inject-error]\nevent = "read_aio"\nerrno = "5"\nsector = "8"\nonce = "on"\n')
        command[-3] = f'file=blkdebug:{cfg}:{IMAGE},if=none,format=raw,id=d0'
    if name.endswith('_neighbor'):
        cfg = run.LOGS / f'{name}.conf'
        cfg.write_text('[inject-error]\nevent = "read_aio"\nerrno = "5"\nsector = "160000"\n')
        command[-3] = f'file=blkdebug:{cfg}:{IMAGE},if=none,format=raw,id=d0'
    if name.endswith(('_recover', '_unplug')):
        with log.open('wb') as out, tempfile.TemporaryDirectory(dir='/dev/shm') as tmp:
            try:
                drive = recovery.unplug if name.endswith('_unplug') else recovery.recover
                drive(name, out, timeout, Path(tmp))
            except (ValueError, OSError, subprocess.SubprocessError) as error:
                out.flush()
                print(f'FAIL {name} ({error})')
                print(*log.read_text(errors='replace').splitlines()[-40:], sep='\n')
                return False
        print('PASS', name, flush=True)
        return True
    with log.open('wb') as out:
        def host(*args, **kw):
            out.flush()
            return subprocess.run(args, stdout=out, stderr=subprocess.STDOUT,
                                  timeout=timeout, **kw).returncode
        def verify():
            start = out.tell()
            status = host('e2fsck', '-fn', IMAGE, env=dict(os.environ, LC_ALL='C'))
            report = log.read_bytes()[start:].decode(errors='replace').splitlines()
            for line in report:
                if line and not line.startswith(('e2fsck ', 'Pass ', f'{IMAGE}: ')):
                    raise ValueError(f'e2fsck complaint: {line}')
            if not any(' files ' in line and ' blocks' in line for line in report):
                raise ValueError('missing e2fsck summary')
            with IMAGE.open("rb") as disk:
                disk.seek(1024 + 58)
                state = int.from_bytes(disk.read(2), "little")
                if state != (0 if name.endswith("_crash") else 1):
                    raise ValueError(f'unexpected s_state {state}')
            return status

        try:
            with tempfile.TemporaryDirectory() as tmp:
                if name.endswith("_root"):
                    (Path(tmp) / "count").write_bytes(bytes(1))
                    init = Path(tmp) / "sbin/init"
                    init.parent.mkdir()
                    shutil.copyfile(Path("build/user") / name, init)
                    (Path(tmp) / "bin").mkdir()
                    (Path(tmp) / "bin/ext4_root").hardlink_to(init)
                if name.endswith("_dirs"):
                    many = Path(tmp) / "many"
                    many.mkdir()
                    for i in range(1000):
                        (many / str(i)).touch()
                if name.endswith("_write"):
                    (Path(tmp) / "big").touch()
                if name.endswith("_alloc"):
                    (Path(tmp) / "reserve").touch()
                if name.endswith('_read'):
                    fixture(Path(tmp))
                if name.endswith('_acl'):
                    foreign(Path(tmp), host)
                if name.endswith("_deep"):
                    (Path(tmp) / "deep").touch()
                    IMAGE.unlink(missing_ok=True)
                    if host("mkfs.ext4", "-qF", "-b4096", "-g32768", "-d", tmp, "-O",
                            journal + ",^metadata_csum,^64bit,extent,flex_bg,^orphan_file", IMAGE, "524288"):
                        raise ValueError("deep image")
                    deep.populate(IMAGE)
                elif name.endswith("_limits"):
                    IMAGE.unlink(missing_ok=True)
                    if host("mkfs.ext4", "-qF", "-b4096", "-N64", "-O",
                            journal + ",^metadata_csum,^64bit,extent,flex_bg", IMAGE, "4096"):
                        raise ValueError("limited inodes")
                elif name.endswith("_full"):
                    IMAGE.unlink(missing_ok=True)
                    if host("mkfs.ext4", "-qF", "-b4096", "-g1024", "-O",
                            journal + ",^metadata_csum,^64bit,extent,flex_bg", IMAGE, "12288"):
                        raise ValueError("small image")
                elif host('scripts/mkimg.sh', IMAGE, env=dict(os.environ, ROOT_TREE=tmp,
                                                                JOURNAL=str(int(journaled(name))))):
                    raise ValueError('mkimg')
            if name.endswith("_dirs"):
                if host("e2fsck", "-fyD", IMAGE) not in (0, 1):
                    raise ValueError("index")
                if host("debugfs", "-R", "stat /many", IMAGE) or "Flags: 0x81000" not in log.read_text():
                    raise ValueError("expected htree")
            if name.endswith('_read'):
                for field, value in [('mtime_extra', 123456789 << 2),
                                     ('uid', 70000), ('gid', 80000), ('mode', '0100640')]:
                    if host('debugfs', '-w', '-R', f'set_inode_field /data {field} {value}', IMAGE):
                        raise ValueError(field)
                if host('e2fsck', '-fyD', IMAGE) not in (0, 1):
                    raise ValueError('index')
                if host('debugfs', '-R', 'stat /many', IMAGE):
                    raise ValueError('debugfs')
                out.flush()
                if 'Flags: 0x81000' not in log.read_text(errors='replace'):
                    raise ValueError('missing htree')
            if name.endswith('_durable'):
                last = 0
                for _ in range(3):
                    start = out.tell()
                    record = asyncio.run(durable(command, out, timeout))
                    out.flush()
                    # debugfs exits 0 on failure, so check that the guest looked.
                    if last and f'verified {last}\n'.encode() not in log.read_bytes()[
                            start:].replace(b'\r', b''):
                        raise ValueError(f'record {last} not verified')
                    last = record
                    host('e2fsck', '-fy', IMAGE)
                    # An empty preen pass must find nothing left to repair.
                    if host('e2fsck', '-fn', IMAGE):
                        raise ValueError('unrepairable volume')
                    if host('debugfs', '-w', '-R', 'rm /last', IMAGE):
                        raise ValueError('debugfs')
                    with tempfile.NamedTemporaryFile('w') as f:
                        f.write(str(last))
                        f.flush()
                        if host('debugfs', '-w', '-R', f'write {f.name} last', IMAGE):
                            raise ValueError('debugfs')
            if name.endswith('_flusher'):
                # Two rounds of five seconds and some slack for a busy host.
                if not asyncio.run(crash(command, out, timeout, b'written', 13)):
                    raise ValueError('guest stopped early')
                if journaled(name):
                    # Replay only. The checks below see what the log held.
                    if host('e2fsck', '-p', '-E', 'journal_only', IMAGE):
                        raise ValueError('journal replay')
                else:
                    host('debugfs', '-w', '-R', 'ssv state 1', IMAGE)
                if verify():
                    raise ValueError('metadata was not written back')
            if name.endswith('_crash'):
                killed = asyncio.run(crash(command, out, timeout))
                check = verify()
                if not killed or check:
                    raise ValueError(f'kill={killed}, e2fsck={check}')
            boots = 2 if name.endswith(('_raw', '_write', '_depth')) else 1
            for boot in range(3 if name.endswith('_root') else boots):
                offset = out.tell()
                args = []
                if name.endswith('_root'):
                    args = ['-append', 'root=/dev/vda' + ('', ' rw ro', ' ro rw')[boot]]
                status = asyncio.run(run.boot(command + args, out, (), timeout))
                check = verify()
                lines = log.read_bytes()[offset:].decode(errors='replace').splitlines()
                if check or status != 0 or 'TEST_PASS ' + name not in lines or any(
                        '[ENOSYS]' in line or 'KERNEL PANIC' in line for line in lines):
                    raise ValueError(f'guest={status}, e2fsck={check}')
                if name.endswith(('_acl', '_filecaps')):
                    attributes(name)
                if name.endswith(('_raw', '_write', '_depth')) and f'boot {boot}' not in lines:
                    raise ValueError('persistence')
                if name.endswith('_flusher') and 'survived' not in lines:
                    raise ValueError('data was not written back')
                if name.endswith('_durable') and f'verified {last}' not in lines:
                    raise ValueError(f'record {last} not verified')
                if name.endswith('_crash') and '[ext4] dirty filesystem, run e2fsck' not in lines:
                    raise ValueError('expected dirty remount')
                if name.endswith('_reject'):
                    for flag in ('encrypt inline_data bigalloc casefold verity 64bit '
                                 'journal_dev meta_bg compress metadata_csum has_journal').split():
                        if '[ext4] unsupported ' + flag not in lines:
                            raise ValueError(flag)
                    if '[ext4] dirty filesystem, run e2fsck' not in lines:
                        raise ValueError('dirty')
        except (ValueError, OSError, subprocess.TimeoutExpired) as error:
            print(f'FAIL {name} ({error})')
            print(*log.read_text(errors='replace').splitlines()[-40:], sep='\n')
            return False
    print('PASS', name, flush=True)
    return True


if __name__ == '__main__':
    import sys
    run.LOGS.mkdir(parents=True, exist_ok=True)
    sys.exit(not test(sys.argv[1], int(sys.argv[2])))
