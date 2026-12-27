#!/usr/bin/env python3
# Pack a console root or one isolated ABI variant of the musl suite.
# entry appends one newc member with its header, name and padding.
import os
from pathlib import Path
import stat
import sys

archive = bytearray()
ino = 0


def entry(path, mode, data=b''):
    global ino
    ino += 1
    name = os.fsencode(path) + b'\0'
    fields = (ino, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(name), 0)
    archive.extend(('070701' + ''.join(f'{x:08x}' for x in fields)).encode())
    for block in (name, data):
        archive.extend(block)
        archive.extend(bytes(-len(archive) % 4))


entry('lib', 0o40755)
MACHINE = os.environ.get('MACHINE') or os.uname().machine
LOADER = f'ld-musl-{MACHINE}.so.1'
entry('lib/' + LOADER, 0o100755, Path('build/musl/usr/lib/libc.so').read_bytes())
entry('lib/libc.so', 0o120777, LOADER.encode())
if sys.argv[2:] == ['--console']:
    for directory in ('bin', 'sbin', 'usr', 'usr/bin', 'usr/sbin', 'etc', 'tmp', 'proc', 'sys', 'dev', 'root',
                      'var', 'var/tmp', 'run', 'mnt', 'newroot'):
        entry(directory, 0o41777 if directory in ('tmp', 'var/tmp') else 0o40755)
    for script in sorted(Path('tests/daily').glob('*.sh')):
        data = script.read_bytes().replace(b'@PIPE@', b'| cat ' * 48).replace(b'aarch64', MACHINE.encode())
        entry('bin/' + script.name, 0o100644, data.replace(b'@DATA@', b'x' * 102399))
    entry('bin/sockpath', 0o100755, Path('build/user/static_sockpath').read_bytes())
    entry('bin/httpsget', 0o100755, Path('build/httpsget').read_bytes())
    # Only distro-selected public Mozilla roots, never local private roots.
    roots = [Path('/usr/share/ca-certificates', name)
             for name in Path('/etc/ca-certificates.conf').read_text().splitlines()
             if name.startswith('mozilla/') and name.endswith('.crt')]
    if not roots:
        raise RuntimeError('install ca-certificates for the console trust store')
    entry('etc/ca-certificates.crt', 0o100644, b'\n'.join(p.read_bytes() for p in roots))
    # Checks and mounts root= before sysvinit runs. mkimg leaves these out.
    entry('init', 0o100755, Path('build/init').read_bytes())
    for name in ('e2fsck', 'resize2fs'):
        entry('sbin/' + name, 0o100755, Path('build/e2fsprogs', name).read_bytes())
    # sysvinit is PID 1 after that. halt also serves reboot and poweroff by name.
    for name in ('init', 'shutdown'):
        entry('sbin/' + name, 0o100755, Path('build/sysvinit', name).read_bytes())
    entry('sbin/console', 0o100755, Path('build/console').read_bytes())
    entry('bin/halt', 0o100755, Path('build/sysvinit/halt').read_bytes())
    for name in ('reboot', 'poweroff'):
        entry('bin/' + name, 0o120777, b'halt')
    entry('etc/inittab', 0o100644, Path('user/inittab').read_bytes())
    for mode in ('static', 'pie'):
        entry('bin/thjob-' + mode, 0o100755, Path('build/user/' + mode + '_thjob').read_bytes())
    for program in ('busybox', 'bash'):
        entry('bin/' + program, 0o100755, Path('build', program, program).read_bytes())
    for link in Path('build/busybox/src/busybox.links').read_text().splitlines():
        # Standard paths, so that packages replace an applet instead of
        # competing with it through the order of PATH.
        if Path(link).name not in ('busybox', 'bash'):
            entry(link[1:], 0o120777, b'busybox' if link.startswith('/bin/') else b'/bin/busybox')
    entry('etc/bash', 0o40755)
    entry('etc/bash/azura.sh', 0o100644, Path('user/azura.sh').read_bytes())
    entry('etc/mtab', 0o120777, b'/proc/mounts')
    # Programs and installers pick their Alpine v3.22 code paths by these files.
    # Same content and layout as alpine-release, which console-base provides.
    release = '3.22.8'
    branch = release.rpartition('.')[0]
    entry('usr/lib', 0o40755)
    entry('usr/lib/os-release', 0o100644, f"""NAME="Alpine Linux"
ID=alpine
VERSION_ID={release}
PRETTY_NAME="Alpine Linux v{branch}"
HOME_URL="https://alpinelinux.org/"
BUG_REPORT_URL="https://gitlab.alpinelinux.org/alpine/aports/-/issues"
""".encode())
    entry('etc/os-release', 0o120777, b'../usr/lib/os-release')
    entry('etc/alpine-release', 0o100644, f'{release}\n'.encode())
    entry('etc/shells', 0o100644, b'/bin/sh\n/bin/ash\n/bin/bash\n')
    # TZif v2 with a fixed UTC type, no transitions and a POSIX fallback.
    utc = b'TZif2' + bytes(34) + b'\1\0\0\0\4' + bytes(6) + b'UTC\0'
    entry('etc/localtime', 0o100644, utc * 2 + b'\nUTC0\n')
    entry('etc/passwd', 0o100644, b'root:x:0:0:root:/:/bin/bash\nnobody:x:65534:65534:nobody:/:/sbin/nologin\n')
    entry('etc/group', 0o100644, b"""root:x:0:
tty:x:5:
disk:x:6:
wheel:x:10:root
input:x:23:
video:x:27:
shadow:x:42:
users:x:100:
nobody:x:65534:
""")
    # make USERS=0 leaves the account tools and password file out.
    if os.environ.get('USERS', '1') == '1':
        entry('home', 0o40755)
        # No password opens root until "passwd" sets one. The console does not ask.
        entry('etc/shadow', 0o100600, b'root:*:0:0:99999:7:::\nnobody:!:0:0:99999:7:::\n')
        entry('usr/libexec', 0o40755)
        entry('usr/libexec/bbsuid', 0o104711, Path('build/bbsuid/busybox').read_bytes())
        for link in Path('build/bbsuid/src/busybox.links').read_text().splitlines():
            if link != '/bin/sh':
                entry(link[1:], 0o120777, b'/usr/libexec/bbsuid')
    entry('root/.bashrc', 0o100644, b'. /etc/profile\n')
    entry('etc/profile', 0o100644, b"""export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin TERM=vt100 TZ=UTC0
unset HISTFILE
if [ "${USER:-root}" = root ]; then
    export HOME=/ USER=root
    PS1='# '
else
    PS1='$ '
fi
if [ -n "$BASH_VERSION" ] && [ -r /etc/bash/azura.sh ]; then . /etc/bash/azura.sh; fi
""")
else:
    root = Path('initramfs')
    for p in sorted(root.rglob('*')):
        mode = p.lstat().st_mode
        if stat.S_ISLNK(mode):
            data = os.fsencode(os.readlink(p))
        elif stat.S_ISDIR(mode):
            data = b''
        elif stat.S_ISREG(mode):
            data = p.read_bytes()
        else:
            raise ValueError(p)
        entry(p.relative_to(root), mode, data)
    for directory in ('bin', 'tmp', 'proc', 'dev'):
        if not (root / directory).exists():
            entry(directory, 0o41777 if directory == 'tmp' else 0o40755)
    for program in map(Path, sys.argv[2:]):
        entry('bin/' + program.name.split('_', 1)[1], 0o100755, program.read_bytes())
    entry('bin/busybox', 0o100755, Path('build/busybox/busybox').read_bytes())
    for name in ('dynhello', 'dynpie', 'dynapp', 'dynmissing', 'libdep.so', 'plugin.so'):
        prefix = 'lib/' if name.endswith('.so') else 'bin/'
        entry(prefix + name, 0o100755, Path('build/dyn', name).read_bytes())
    entry('bin/true', 0o120777, b'busybox')
    entry('child', 0o120777, b'/bin/child')
    entry('bin/sh', 0o120777, b'child')
if sys.argv[2:] != ['--console']:
    entry('etc', 0o40755)
for name, data in {
    'hosts': '127.0.0.1 localhost virt\n10.0.2.2 gateway.test\n10.0.2.3 dns.test\n',
    'resolv.conf': 'nameserver 10.0.2.3\noptions attempts:1 timeout:1\n',
    'services': 'domain 53/udp\ndomain 53/tcp\nhttp 80/tcp www\nhttps 443/tcp\nssh 22/tcp\ntelnet 23/tcp\n',
    'protocols': 'ip 0 IP\nicmp 1 ICMP\ntcp 6 TCP\nudp 17 UDP\n',
    'nsswitch-free': 'hosts: files dns\n',
}.items():
    entry('etc/' + name, 0o100644, data.encode())
for app in ("fbdemo", "fbterm-lite"):
    entry("bin/" + app, 0o100755, Path("build", app).read_bytes())
entry('TRAILER!!!', 0)
Path(sys.argv[1]).write_bytes(archive)
