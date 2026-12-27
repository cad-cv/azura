# Guests with USB and virtio-gpu. configure adds the QEMU devices and
# returns the UART script of a case, verify checks host side results.
import asyncio
import json
import struct
import subprocess
import journal
import qmp_input
import vnc
from qmp_input import key


# What gpudisplay and gpuatomic draw as the pointer.
CURSOR = b''.join((x << 16 | y << 8 | 0xff000055).to_bytes(4, 'little') for y in range(64) for x in range(64))


async def qmp(path, *commands):
    reader, writer = await qmp_input.connect(path)
    try:
        for name, args in commands:
            await qmp_input.execute(reader, writer, name, **args)
    except (ConnectionError, json.JSONDecodeError):
        pass  # the guest saw the change and exited before the reply
    finally:
        writer.close()
    return b''


def usb_input(path):
    move = [dict(type='abs', data=dict(axis=axis, value=value))
            for axis, value in [('x', 12345), ('y', 23456)]]
    button = [[dict(type='btn', data=dict(button='left', down=d))] for d in (True, False)]
    shift = [[key(k, d)] for k, d in [('shift', True), ('b', True), ('b', False), ('shift', False)]]
    # The tablet hides the mouse from QEMU's pointer routing, so it goes first.
    relative = [[dict(type='rel', data=dict(axis='x', value=5)),
                 dict(type='rel', data=dict(axis='y', value=-7))],
                [dict(type='btn', data=dict(button='wheel-up', down=True))],
                [dict(type='btn', data=dict(button='wheel-up', down=False))]]

    async def mouse():
        await qmp(path, ('device_del', dict(id='tablet')))
        try:
            return await qmp_input.inject(path, relative, .05)
        except ConnectionError:  # the last event ends the test
            return b''

    return [(b'shift ready', lambda: qmp_input.inject(path, shift, .02), .02),
            (b'hold ready', lambda: qmp_input.inject(path, [[key('a', True)]]), .02),
            (b'release ready', lambda: qmp_input.inject(path, [[key('a', False)]]), .02),
            (b'tablet ready', lambda: qmp_input.inject(path, [move + button[0], button[1]], .05), .02),
            (b'unplug ready', lambda: qmp(path, ('device_del', dict(id='keyboard'))), .1),
            (b'plug ready', lambda: qmp(path, ('device_add', dict(driver='usb-kbd', bus='xhci.0', id='second'))), .02),
            (b'again ready', lambda: qmp_input.inject(path, [[key('c', True)], [key('c', False)]], .05), .02),
            (b'mouse ready', mouse, .02),
            (b'tablet back', lambda: qmp(path, ('device_add', dict(driver='usb-tablet', bus='xhci.0'))), .02)]


def replug(name, path):
    add = dict(driver='usb-storage', bus='xhci.0', drive='stick', id='storage')
    add['share-rw'] = True  # QEMU lets go of the old device a little later
    if '_uas' in name:  # attach once the disk is in
        plug = [('device_add', dict(driver='usb-uas', bus='xhci.0', id='storage')),
                ('device_add', dict(add, driver='scsi-hd', bus='storage.0', id='disk')),
                ('qom-set', dict(path='/machine/peripheral/storage', property='attached', value=True))]
        script = [(b'unplug ready', lambda: qmp(path, ('device_del', dict(id='storage'))), .1),
                  (b'plug ready', lambda: qmp(path, *plug), .3)]
        return script + [(b'unplug again', script[0][1], .1), (b'plug again', script[1][1], .3)] \
            if name.endswith('disk') else script
    script = []
    for when in (b'ready', b'again'):
        if when == b'again' and name.endswith('_usbyanklog'):
            add = dict(add, drive='plain')
        script += [(b'unplug ' + when, lambda: qmp(path, ('device_del', dict(id='storage'))), .1),
                   (b'plug ' + when, lambda add=add: qmp(path, ('device_add', add)), .3)]
    return script if name.endswith(('_usbdisk', '_usbyank', '_usbyanklog')) else script[:2]


# A DOS table whose last two entries lie outside the disk.
def table():
    entry = struct.Struct('<4xB3xII').pack
    return (entry(0x83, 2048, 4096) + entry(12, 8193, 101) + entry(0x83, 32768, 1) +
            entry(0x83, 30000, 0xffffffff) + b'\x55\xaa')


# ext4 on the first partition of a GPT disk.
def partitioned(stick, root, *options):
    root.mkdir(exist_ok=True)
    (root / 'hello').write_text('world')
    stick.write_bytes(b'')
    with stick.open('r+b') as f:
        f.truncate(66 << 20)
    subprocess.run(['sfdisk', '-q', str(stick)], input=b'label: gpt\nstart=2048, size=122880\n', check=True)
    subprocess.run(['mke2fs', '-q', '-F', '-t', 'ext4', '-b', '4096', '-O', '^has_journal,^64bit,^metadata_csum', *options,
                    '-E', 'offset=1048576', '-d', str(root), str(stick), '60M'],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


# The journal ended in the middle of its work, so there must be something to
# replay. The second disk was unmounted properly.
def yanked(stick, plain):
    volume = stick.with_suffix('.part')
    volume.write_bytes(stick.read_bytes()[1 << 20:61 << 20])
    head = subprocess.run(['dumpe2fs', '-h', str(volume)], capture_output=True, text=True).stdout
    if 'needs_recovery' not in head:
        return 'journal was closed'
    try:
        journal.repaired(volume)
        kept = subprocess.run(['debugfs', '-R', 'cat /kept', str(volume)], capture_output=True).stdout
        if kept != b'kept':
            return 'synced data'
        volume.write_bytes(plain.read_bytes()[1 << 20:61 << 20])
        journal.strict(volume)
    except ValueError as error:
        return str(error)
    volume.unlink()
    plain.unlink()
    return None


def images(logs, name):
    stick = logs / f'{name}.usb.img'
    if name.endswith('_usbyank'):
        partitioned(stick, logs / f'{name}.root')
    elif name.endswith('_usbyanklog'):
        partitioned(stick, logs / f'{name}.root', '-O', 'has_journal', '-J', 'size=4')
        partitioned(logs / f'{name}.plain.img', logs / f'{name}.root')
    elif name.endswith(('_usbvolume', '_uasvolume')):
        root = logs / f'{name}.root'
        root.mkdir(exist_ok=True)
        (root / 'hello').write_text('world')
        stick.unlink(missing_ok=True)
        subprocess.run(['mke2fs', '-q', '-t', 'ext4', '-b', '4096', '-O', '^has_journal,^64bit,^metadata_csum',
                        '-d', str(root), str(stick), '64M'], check=True, stdout=subprocess.DEVNULL)
    else:
        words = (16 << 20) // 4
        stick.write_bytes(struct.pack(f'<{words}I', *(i * 2654435761 & 0xffffffff for i in range(words))))
        if name.endswith(('_usbparts', '_usbswap')):
            with stick.open('r+b') as f:
                f.seek(446)
                f.write(table())
    return stick


# Compare the screen with the pattern of tests/musl/gpu.c. A frame may still be
# on its way, so look again for a while.
async def pattern(path, seed, width, height):
    ppm = path.with_suffix('.ppm').absolute()
    expected = b''.join(((x * 7 + y * 13 + seed) * 0x010305 & 0xffffff).to_bytes(3, 'big')
                        for y in range(height) for x in range(width))
    for _ in range(20):
        await qmp(path, ('screendump', dict(filename=str(ppm))))
        head, size, _, data = ppm.read_bytes().split(b'\n', 3)
        if size == b'%d %d' % (width, height) and data == expected:
            ppm.unlink()
            return b'\n'
        await asyncio.sleep(.1)
    return b'x\n'


def configure(name, command, logs):
    case = name.partition('_')[2]
    path = logs / (name + '.qmp')
    control = ['-qmp', f'unix:{path},server=on,wait=off']
    if case == 'netspaces':  # a network that no server on the host belongs to
        command += ['-netdev', 'user,id=n0,restrict=on', '-device', 'virtio-net-device,netdev=n0']
    if case == 'usbinput':
        command += ['-device', 'qemu-xhci,id=xhci', '-device', 'usb-kbd,id=keyboard', '-device', 'usb-mouse',
                    '-device', 'usb-tablet,id=tablet', *control]
        return usb_input(path)
    if case in ('usbdisk', 'usbvolume', 'usbparts', 'usbyank', 'usbyanklog', 'usbswap', 'uasdisk', 'uasvolume'):
        stick = images(logs, name)
        image = f'driver=file,filename={stick},node-name=stick'
        if case in ('usbdisk', 'uasdisk'):  # with an unreadable sector at 12 MiB
            image = (f'driver=blkdebug,image.driver=file,image.filename={stick},node-name=stick,inject-error.0.event=none,'
                     'inject-error.0.iotype=read,inject-error.0.sector=24576,inject-error.0.errno=5')
        command += ['-device', 'qemu-xhci,id=xhci' + (',p3=0' if case == 'uasvolume' else ''), '-blockdev', image, *control]
        if case.startswith('uas'):
            command += ['-device', 'usb-uas,id=storage', '-device', 'scsi-hd,bus=storage.0,drive=stick,id=disk,share-rw=on']
        else:
            command += ['-device', 'usb-storage,drive=stick,id=storage,share-rw=on']
        if case == 'usbyanklog':
            command += ['-blockdev', f'driver=file,filename={logs / name}.plain.img,node-name=plain']
        if case in ('usbdisk', 'usbparts', 'uasdisk'):
            command += ['-drive', 'driver=null-co,size=1M,if=none,id=none', '-device', 'virtio-blk-device,drive=none']
        if case == 'usbswap':
            disk = logs / f'{name}.disk.img'
            with disk.open('wb') as f:
                f.truncate(16 << 20)
            command += ['-drive', f'file={disk},if=none,format=raw,id=d0', '-device', 'virtio-blk-device,drive=d0']
            return None
        return replug(name, path)
    if case == 'gpudisplay':
        screen = logs / (name + '.vnc')
        command += ['-device', 'virtio-gpu-device', '-vnc', f'unix:{screen}', *control]
        return [(b'resize ready', lambda: vnc.resize(screen, 1600, 900), 0),
                (b'show 8 1600 900', lambda: pattern(path, 8, 1600, 900), 0),
                (b'cursor ready', lambda: vnc.cursor(screen, 3, 4, CURSOR), 0)]
    if case == 'gpuatomic':
        screen = logs / (name + '.vnc')
        command += ['-device', 'virtio-gpu-device', '-vnc', f'unix:{screen}', *control]
        shows = [(b'show %d 800 600' % n, lambda n=n: pattern(path, n, 800, 600), 0) for n in (5, 6, 7, 9, 5)]
        return shows[:3] + [(b'cursor ready', lambda: vnc.cursor(screen, 3, 4, CURSOR), 0)] + shows[3:]
    if case == 'gpucold':  # a raw stick, and a volume that holds the user memory
        volume = logs / f'{name}.volume.img'
        volume.unlink(missing_ok=True)
        subprocess.run(['mke2fs', '-q', '-t', 'ext4', '-b', '4096', '-O', '^64bit,^metadata_csum', '-J', 'size=4',
                        str(volume), '40M'], check=True, stdout=subprocess.DEVNULL)
        command += ['-device', 'virtio-gpu-device', '-device', 'qemu-xhci',
                    '-drive', f'file={images(logs, name)},if=none,format=raw,id=stick', '-device', 'usb-storage,drive=stick',
                    '-drive', f'file={volume},if=none,format=raw,id=d0', '-device', 'virtio-blk-device,drive=d0']
    if case == 'gpu':
        command += ['-device', 'virtio-gpu-device', *control]
        frames = [(1, 1024, 768), (2, 1280, 720), (3, 1024, 768), (4, 1024, 768),
                  (5, 800, 600), (6, 800, 600), (7, 800, 600), (4, 1024, 768)]
        return [(b'show %d %d %d' % f, lambda f=f: pattern(path, *f), 0) for f in frames]
    return None


def verify(name, logs):
    case = name.partition('_')[2]
    if case == 'gpucold':
        volume = logs / f'{name}.volume.img'
        if subprocess.run(['e2fsck', '-fn', str(volume)], capture_output=True).returncode:
            return 'e2fsck'
        volume.unlink()
        (logs / f'{name}.usb.img').unlink()
    if case in ('usbvolume', 'uasvolume'):
        stick = logs / f'{name}.usb.img'
        if subprocess.run(['e2fsck', '-fn', str(stick)], capture_output=True).returncode:
            return 'e2fsck'
        stick.unlink()
    if case == 'usbyanklog':
        stick = logs / f'{name}.usb.img'
        reason = yanked(stick, logs / f'{name}.plain.img')
        if reason:
            return reason
        stick.unlink()
    if case == 'usbswap':
        (logs / f'{name}.usb.img').unlink()
        (logs / f'{name}.disk.img').unlink()
    if case in ('usbparts', 'usbyank'):
        stick = logs / f'{name}.usb.img'
        end = (8193 + 101) * 512
        if case == 'usbparts' and stick.read_bytes()[end - 100:end] != b'\7' * 100:
            return 'image contents'
        stick.unlink()
    if case in ('usbdisk', 'uasdisk'):
        stick = logs / f'{name}.usb.img'
        data = stick.read_bytes()
        at = 4 << 20
        if any(data[at + i * 100000:at + (i + 1) * 100000] != bytes([(at + i * 100000) // 100000 + 1]) * 100000
               for i in range(41)):
            return 'image contents'
        stick.unlink()
    return None
