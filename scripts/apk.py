#!/usr/bin/env python3
"""Build signed v2 packages and bootstrap a console with native apk.
ARCH names the machine, the host by default. prepare downloads pinned inputs. install uses only the verified cache. It puts
GNU coreutils over the BusyBox links, console_base describes the fallbacks.
SSH=1 adds the OpenSSH server (x86_64 only).
"""
import gzip
import hashlib
import io
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess as sp
import sys
import tarfile
import tempfile

URL = 'https://dl-cdn.alpinelinux.org/alpine/v3.22'
CACHE = Path('build/apk').resolve()
HOST = platform.machine()
MACHINE = {'arm64': 'aarch64'}.get(os.environ.get('ARCH'), os.environ.get('ARCH')) or HOST
# The mirror keeps only the latest one for x86_64.
STATICS = {'aarch64': 'apk-tools-static-2.14.14-r0.apk', 'x86_64': 'apk-tools-static-2.14.15-r0.apk'}
STATIC = STATICS[MACHINE]
KEYS = 'alpine-keys-2.5-r0.apk'
BUNDLE = MACHINE + '/ca-certificates-bundle-20261020-r0.apk'
# GNU coreutils with everything it links against.
COREUTILS = {
    'aarch64': {
        'coreutils-9.7-r1.apk': '21f18340e86ad91c716594d64401e329cb2d3e081ee1530d231bc75f63d7f0f3',
        'coreutils-env-9.7-r1.apk': '8e6434f3d22a0cce08eda7324b45fdcbd14875fa0f0283be9dce4e5eeb87d206',
        'coreutils-fmt-9.7-r1.apk': 'd5703d41861d4f1dd181506ede14db1fae7a4ee059f1e7fa9897690d1c147b2a',
        'coreutils-sha512sum-9.7-r1.apk': '156a49056c2c2b194d3eaa7ca06c1ee0588ea0a95559ae90a701040b355095d8',
        'acl-libs-2.3.2-r1.apk': '373be0917b78687e94e813ad1a5afdddb798fed414e23566eb237effdcecaeea',
        'libattr-2.5.2-r2.apk': '8183dcc2924677e78ce1e25e087fc71113c66801939fdbfcbc36e2811242a4dd',
        'libcrypto3-3.5.10-r0.apk': 'a22ab2d4e0413ea6ac2d2050b84c7ac609b581d1ecdb3abbc86a350c5fc37c64',
        'utmps-libs-0.1.3.1-r0.apk': 'dbc6a9bd1d1899074b60ada4ad7e8d3ce6eaabb5d9e3ff532c27d78c82d38a40',
        'skalibs-libs-2.14.4.0-r0.apk': 'cf56900eea79347e8ccdaccb2917a19dae138d1eb083b4b80f85ea1bd73998be',
    },
    'x86_64': {
        'coreutils-9.7-r1.apk': 'f560dcf395e376abbfaf8fccd913d7260100975818c6cb9094832c13c75321c8',
        'coreutils-env-9.7-r1.apk': 'd1f0969fc5446ec74042600e4ed36c61a7bcb5750b391e1c78143afc90a8e4ad',
        'coreutils-fmt-9.7-r1.apk': 'e50150bef53ac1a6adade0647cd59b3064f3b0cc6e49307591b6f8af2507c359',
        'coreutils-sha512sum-9.7-r1.apk': 'e42e5ffdf14f4b27cfc29538b367489c06533c2eaa451151d0140016d5d08438',
        'acl-libs-2.3.2-r1.apk': '83c35935dcc0d592f65bc4626cec243b2c5f1a0a3d3e1361f10c4bb221a941f1',
        'libattr-2.5.2-r2.apk': '1e2331a0e828bd5c61dd45b321ae2b88b9eceae5732100fd95270fe9981bff21',
        'libcrypto3-3.5.10-r0.apk': '762d658b351f5854816a2586af41b0f260797359208c29bf211aabf592829ae9',
        'utmps-libs-0.1.3.1-r0.apk': '3d1b9714c720828355c2b231fa188791f2b3e5dc26999681765d5adbbf951989',
        'skalibs-libs-2.14.4.0-r0.apk': 'b00cb52d7c9c1309b2c2a11b654162ebabd728cf61898326aeffb39f2a27240a',
    },
}
COREUTILS = {f'{MACHINE}/{name}': digest for name, digest in COREUTILS[MACHINE].items()}
SERVER = {
    'openssh-server-10.0_p1-r12.apk': 'd9a0696377f07111001adf03f8437e5af17d9a8ec6282684fa4f8e7b11e4006d',
    'openssh-server-common-10.0_p1-r12.apk': '62141093d474c2450ac453a38bd378f9abd56df3515c62cea7e48b8a565f9ba2',
    'openssh-sftp-server-10.0_p1-r12.apk': '3273eb13f666e34bd797c10f68f844b3e2a839bb2fce764bc5a4cbff655cd9e9',
    'openssh-keygen-10.0_p1-r12.apk': '575b42e5e6122c3a70f50559f09a827e8b68b2dc3ce2da8696291183f215ffd8',
    'zlib-1.4-r0.apk': 'a271d6491037f7037010ac98b40f7d2b81c733f425b20294ee771b6ed7571038',
}
SERVER = {'x86_64/' + name: digest for name, digest in SERVER.items()} if os.environ.get('SSH') == '1' else {}
# Raise this when console-base changes, make upgrade-disk relies on it.
BASE_VERSION = '1.4-r0'
FALLBACKS = 'usr/share/console-base/fallbacks'
# Runs after any change to a command directory. Alpine's busybox package
# brings its applets back in the same way.
TRIGGER = f"""#!/bin/busybox sh
while read -r link target; do
    [ -e "$link" ] || [ -L "$link" ] || /bin/busybox ln -s "$target" "$link"
done </{FALLBACKS}
""".encode()
PINS = {
    'aarch64/ca-certificates-bundle-20261020-r0.apk': 'eb15a8dba0e6ae8c540d172836d44fe058d6c64adc4a2fca5d2c6eaffa015f1c',
    'x86_64/ca-certificates-bundle-20261020-r0.apk': 'd35216a0a9adde79031df246759bad03f235cf201bf0aff8436b88bff59594eb',
    'aarch64/' + STATICS['aarch64']: '651f2424b6f9cc57481780608936b2f91b1847ae41f4142ac5fd530c9eb4badf',
    'x86_64/' + STATICS['x86_64']: '1e3f3ef9b817b148990ebd266c3560b200741773b91cc6bfdb484bd929dce854',
    'aarch64/' + KEYS: '2e4c85ae16cabeb53b4145006f883bf8e57d454bd3faff14d35ec7d8a0d05b1a',
    'x86_64/' + KEYS: '1069fa68769607690e46b0d689f1ad9b5e346be2752ece313685b4f29ec70e25',
    **COREUTILS,
    **SERVER,
}


def cached(name, download=False):
    digest = PINS[name]
    path = CACHE / name
    if download and not path.exists():
        path.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=path.parent) as tmp:
            part = Path(tmp) / path.name
            sp.run(['curl', '-fsSL', '--proto', '=https', URL + '/main/' + name,
                    '-o', part], check=True)
            if hashlib.sha256(part.read_bytes()).hexdigest() != digest:
                raise ValueError(name)
            part.replace(path)
    if hashlib.sha256(path.read_bytes()).hexdigest() != digest:
        raise ValueError('bad checksum ' + name)
    return path


def member(files, final=False):
    stream = io.BytesIO()
    with tarfile.open(fileobj=stream, mode='w') as archive:
        for name, data in files.items():
            if isinstance(data, Path):
                entry = archive.gettarinfo(str(data), name)
                entry.uid = entry.gid = 0
                entry.uname = entry.gname = 'root'
                data = data.read_bytes() if entry.isfile() else b''
            else:
                entry = tarfile.TarInfo(name)
                entry.mode = 0o755 if name.startswith('.') else 0o644
                entry.size = len(data)
            if final and (entry.isfile() or entry.issym()):
                content = entry.linkname.encode() if entry.issym() else data
                entry.pax_headers['APK-TOOLS.checksum.SHA1'] = hashlib.sha1(content).hexdigest()
            archive.addfile(entry, io.BytesIO(data))
        end = archive.offset
    # Signature and control tar streams must continue into the next member.
    return gzip.compress(stream.getvalue()[:None if final else end], mtime=0)


def keypair(work, keys):
    key = work / 'local.rsa'
    keys.mkdir(parents=True, exist_ok=True)
    sp.run(['openssl', 'genrsa', '-out', key, '2048'], check=True)
    sp.run(['openssl', 'rsa', '-in', key, '-pubout', '-out', keys / 'local.rsa.pub'],
           check=True, stderr=sp.DEVNULL)
    return key


def signed(key, body):
    sig = sp.check_output(['openssl', 'dgst', '-sha1', '-sign', key], input=body)
    return member({'.SIGN.RSA.local.rsa.pub': sig}) + body


def package(key, dest, name, files, meta='', scripts=None, version='1.0-r0'):
    payload = member(files, True)
    info = f"""pkgname = {name}
pkgver = {version}
pkgdesc = {name}
arch = {MACHINE}
size = {sum(f.lstat().st_size if isinstance(f, Path) else len(f) for f in files.values())}
{meta}datahash = {hashlib.sha256(payload).hexdigest()}
"""
    control = member({'.PKGINFO': info.encode(), **(scripts or {})})
    path = dest / f'{name}-{version}.apk'
    path.write_bytes(signed(key, control) + payload)
    return path


def native(work):
    apk = work / 'apk'
    with tarfile.open(cached(HOST + '/' + STATICS[HOST])) as archive:
        apk.write_bytes(archive.extractfile('sbin/apk.static').read())
    apk.chmod(0o755)
    return apk


def console_base(key, dest, tree):
    """Package the console tree and return it with its unowned fallback links.

    Packages must be able to take over a BusyBox applet or Bash. A file owned
    by console-base makes that install fail, and apk then repeats a bare
    "1 error" on every later command until the package is fixed.
    """
    (tree / 'sbin/apk').symlink_to('apk.static')
    (tree / 'bin/apk').symlink_to('../sbin/apk.static')
    (tree / 'usr/libexec').mkdir(parents=True, exist_ok=True)
    (tree / 'bin/bash').rename(tree / 'usr/libexec/bash-static')
    (tree / 'bin/bash').symlink_to('/usr/libexec/bash-static')
    links = {}
    for directory in ('bin', 'sbin', 'usr/bin', 'usr/sbin'):
        for path in sorted((tree / directory).iterdir()):
            target = os.readlink(path) if path.is_symlink() else ''
            # The login shell stays protected.
            if target.endswith(('busybox', 'bash-static', 'bbsuid')) and path.name not in ('sh', 'ash'):
                links[str(path.relative_to(tree))] = target
                path.unlink()
    (tree / FALLBACKS).parent.mkdir(parents=True)
    (tree / FALLBACKS).write_text(''.join(f'/{link} {target}\n' for link, target in links.items()))
    (tree / 'etc/apk').mkdir()
    (tree / 'etc/apk/repositories').write_text(''.join(
        f'{URL}/{repo}\n' for repo in ('main', 'community')))
    # musl-dev requires the exact Alpine revision, even for the same libc ABI.
    base = package(key, dest, 'console-base',
                   {str(p.relative_to(tree)): p for p in sorted(tree.rglob('*'))},
                   f'provides = musl=1.2.5-r13\nprovides = so:libc.musl-{MACHINE}.so.1=1\n'
                   f'provides = alpine-release={(tree / "etc/alpine-release").read_text().strip()}-r0\n'
                   'provides = busybox=1.37.0\nprovides = /bin/sh\n'
                   'triggers = /bin /sbin /usr/bin /usr/sbin\n',
                   {'.trigger': TRIGGER}, BASE_VERSION)
    return base, links


def install(tree, root, work):
    apk = native(work)
    keys = root / 'etc/apk/keys'
    keys.mkdir(parents=True)
    alpine = cached(MACHINE + '/' + KEYS)
    with tarfile.open(alpine) as archive:
        for entry in archive:
            if entry.name.startswith('etc/apk/keys/') and entry.isfile():
                (keys / Path(entry.name).name).write_bytes(archive.extractfile(entry).read())
    key = keypair(work, keys)
    # Install by name from a signed index. Package files on the command line
    # would pin their exact hash in the guest's world and block upgrades.
    repo = work / 'repo' / MACHINE
    repo.mkdir(parents=True)
    base, links = console_base(key, repo, tree)
    pinned = [MACHINE + '/' + KEYS, BUNDLE, MACHINE + '/' + STATIC, *COREUTILS, *SERVER]
    for name in pinned:
        shutil.copy(cached(name), repo)
    index = repo / 'APKINDEX.tar.gz'
    sp.run([apk, '--keys-dir', keys, 'index', '--quiet', '--rewrite-arch', MACHINE, '-o', index,
            *sorted(repo.glob('*.apk'))], check=True)
    index.write_bytes(signed(key, index.read_bytes()))
    args = [apk, '--root', root, '--arch', MACHINE, '--initdb', '--no-network', '--no-cache',
            '--no-scripts', '--repository', work / 'repo', 'add',
            'alpine-keys', 'ca-certificates-bundle', 'apk-tools-static', 'console-base', 'coreutils',
            *(['openssh-server', 'openssh-sftp-server'] if SERVER else [])]
    result = sp.run(args, stderr=sp.PIPE, text=True)
    # Static apk cannot see fakeroot. Apply ownership in the mkfs process
    # instead and restore directory modes before handing it the staging tree.
    for line in result.stderr.splitlines():
        if os.getuid() and re.fullmatch(r'ERROR: [0-9]+ errors updating directory permissions', line):
            print('Applying directory permissions during image creation')
        else:
            print(line, file=sys.stderr)
    result.check_returncode()
    for d in root.rglob('*'):
        if not d.is_symlink() and d.is_dir():
            original = tree / d.relative_to(root)
            d.chmod(original.stat().st_mode & 0o7777 if original.exists() else 0o755)
    # Without root apk cannot chown a file and then leaves its set-ID bits off.
    for path in tree.rglob('*'):
        mode = path.lstat().st_mode
        if path.is_file() and not path.is_symlink() and mode & 0o6000:
            (root / path.relative_to(tree)).chmod(mode & 0o7777)
    # coreutils already owns its commands, BusyBox supplies the others.
    for name, target in links.items():
        if not (root / name).is_symlink() and not (root / name).exists():
            (root / name).symlink_to(target)
    (keys / 'local.rsa.pub').unlink()


if __name__ == '__main__':
    if sys.argv[1] == 'prepare':
        for name in (BUNDLE, MACHINE + '/' + KEYS, MACHINE + '/' + STATIC, HOST + '/' + STATICS[HOST], *COREUTILS, *SERVER):
            cached(name, True)
    else:
        with tempfile.TemporaryDirectory() as tmp:
            install(Path(sys.argv[2]), Path(sys.argv[3]), Path(tmp))
