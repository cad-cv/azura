# Exercise signed v2 transactions in an isolated ext4 console without a NIC.
# repository builds the fixtures and exercise verifies them across PSCI reset.
import machine
import os
from pathlib import Path
import re
import select
import shutil
import subprocess as sp
import sys
import tempfile
import time

sys.path.insert(0, 'scripts')
import apk


def repository(work, tree):
    repo = tree / 'repo' / machine.MACHINE
    repo.mkdir(parents=True)
    key = apk.keypair(work, repo)
    shutil.copy('build/chroot-test', tree / 'chroot-test')
    pkg = apk.package(key, repo, 'sample', {'opt': tree, 'opt/item': b'signed\n'},
                      'triggers = /opt\n', {
                          '.pre-install': b'#!/bin/sh\necho pre >/steps\n',
                          '.post-install': b'#!/bin/sh\ncat /opt/item >>/steps\n',
                          '.trigger': b'#!/bin/sh\necho trigger "$@" >>/steps\n',
                          '.post-deinstall': b'#!/bin/sh\necho removed >>/steps\n'})
    tools = apk.package(key, repo, 'tools', {'bin': tree, 'bin/mine': b'package tool\n'})
    # Alpine's bash and other real packages replace commands the console has.
    program = work / 'bash'
    program.write_text('#!/bin/sh\necho package bash\n')
    program.chmod(0o755)
    shell = apk.package(key, repo, 'bash', {'bin': tree, 'bin/bash': program})
    clash = apk.package(key, repo, 'clash', {'sbin': tree, 'sbin/init': b'bad'})
    index = repo / 'APKINDEX.tar.gz'
    sp.run([apk.native(work), '--keys-dir', repo, 'index', '-o', index, pkg, clash, shell, tools], check=True)
    index.write_bytes(apk.signed(key, index.read_bytes()))


def exercise(q):
    def read(marker=b'# '):
        data = b''
        end = time.monotonic() + 40
        while marker not in data:
            wait = end - time.monotonic()
            assert wait > 0 and select.select([q.stdout], [], [], wait)[0], data
            chunk = os.read(q.stdout.fileno(), 8192)
            assert chunk, data
            data += chunk
        result = data.decode(errors='replace').replace('\r', '')
        print(result, flush=True)
        return result

    def command(cmd, success=True):
        q.stdin.write((cmd + '; echo result=$?\n').encode())
        q.stdin.flush()
        out = read()
        status = re.search(r'^result=([0-9]+)$', out, re.M)
        assert status and (int(status[1]) == 0) == success
        return out

    read()
    assert 'chroot ok' in command('/chroot-test')
    command('echo /repo >/etc/apk/repositories')
    assert 'UNTRUSTED signature' in command('apk update', False)
    command('cp /repo/' + machine.MACHINE + '/local.rsa.pub /etc/apk/keys/')
    command('apk update')
    command('test -s /etc/ssl/cert.pem && test -L /bin/true')
    assert 'alpine 3.22.' in command('. /etc/os-release; echo $ID $VERSION_ID')
    command('. /usr/lib/os-release; test "$(cat /etc/alpine-release)" = $VERSION_ID')
    assert 'console-base-' in command('apk info -W /etc/alpine-release')
    command('apk info -e alpine-release')
    # GNU coreutils wins over BusyBox by PATH, by absolute path and when
    # started from another applet. BusyBox keeps the remaining commands.
    for name in ('/bin/cat', '/usr/bin/sha256sum', 'sort', 'env', 'chroot'):
        assert '(GNU coreutils)' in command(name + ' --version')
    assert '(GNU coreutils)' in command('find /etc/passwd -exec sha256sum --version \\;')
    assert '(GNU coreutils)' in command('echo --version | xargs sort')
    command('for c in awk grep sed find tar vi mount umount ps dmesg ip; do '
            'case $(readlink $(command -v $c)) in *busybox) ;; *) false; break;; esac; done')
    assert 'BusyBox' in command('busybox sort --help 2>&1')
    command('cd /tmp; echo one >a; echo two >b; sha256sum a b >sums')
    assert 'a: OK\nb: OK\n' in command('sha256sum -c sums')
    out = command('echo bad >b; sha256sum -c sums', False)
    assert 'a: OK\nb: FAILED\n' in out and '1 computed checksum did NOT match' in out
    out = command('rm b; sha256sum -c sums', False)
    assert 'b: FAILED open or read' in out
    command('echo junk >>sums; sha256sum -c --strict --ignore-missing sums', False)
    command('echo junk >none; sha256sum -c none', False)
    command('df -h / && cd /')
    for name in ('/bin/cat', '/usr/bin/sha256sum'):
        assert 'coreutils-' in command('apk info -W ' + name)
    # A package owning /bin/bash used to fail and leave a bare "1 error"
    # behind on every later command.
    assert 'rror' not in command('apk --no-progress add bash')
    assert 'package bash' in command('bash')
    assert 'rror' not in command('apk --no-progress add tools')
    assert 'rror' not in command('apk --no-progress del bash')
    assert 'static-5.2' in command("bash -c 'echo static-$BASH_VERSION'")
    assert 'tools-' in command('apk info -W /bin/mine')
    assert 'package tool\n' in command('cat /bin/mine')
    assert 'ca-certificates-bundle-' in command('apk info -W /etc/ssl/cert.pem')
    command('apk --no-progress add sample')
    assert 'sample-' in command('apk info -W /opt/item')
    assert 'pre\nsigned\ntrigger /opt\n' in command('cat /steps')
    command('apk --no-progress del sample')
    assert 'removed\n' in command('cat /steps')
    command('test ! -e /opt/item')
    assert 'rror' not in command('apk --no-progress del coreutils')
    command('cd /tmp; echo one >a; sha256sum a | sha256sum -c; cd /')
    for name in ('/bin/cat', '/usr/bin/sha256sum', '/bin/true'):
        assert 'busybox' in command('readlink ' + name)
    assert 'trying to overwrite' in command('apk --no-progress add clash', False)
    for name in ('/sbin/init', '/bin/busybox', '/bin/sh', '/usr/libexec/bash-static', machine.LOADER):
        assert 'console-base-' in command('apk info -W ' + name)
    q.stdin.write(b'reboot\n')
    q.stdin.flush()
    read(b'root=/dev/vda rw')
    read()
    command('test ! -e /opt/item && test -s /steps')
    command('apk info -e sample', False)
    q.stdin.write(b'poweroff\n')
    q.stdin.flush()
    assert q.wait(timeout=15) == 0


with tempfile.TemporaryDirectory() as tmp:
    work = Path(tmp)
    tree = work / 'extra'
    repository(work, tree)
    disk = work / 'disk.img'
    sp.run(['scripts/mkimg.sh', disk, 'build/console.cpio'], check=True,
           env=dict(os.environ, APK_ROOT='1', ROOT_TREE=str(tree)))
    with sp.Popen(machine.command(['qemu-system-aarch64', '-M', 'virt,gic-version=2', '-cpu', 'cortex-a72',
                   '-m', '1G', '-global', 'virtio-mmio.force-legacy=false', '-nic', 'none',
                   '-device', 'virtio-rng-device', '-display', 'none', '-serial', 'stdio',
                   '-kernel', 'build/kernel.elf', '-append', 'root=/dev/vda',
                   '-drive', f'file={disk},if=none,format=raw,id=d0',
                   '-device', 'virtio-blk-device,drive=d0']),
                  stdin=sp.PIPE, stdout=sp.PIPE, stderr=sp.STDOUT) as guest:
        try:
            exercise(guest)
        finally:
            guest.kill()
    sp.run(['e2fsck', '-fn', disk], check=True)
    with disk.open('rb') as image:
        image.seek(1024 + 58)
        assert image.read(2) == b'\x01\x00'
