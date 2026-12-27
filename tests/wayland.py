#!/usr/bin/env python3
"""The desktop disk from the outside: main boots a throwaway view of it, types
on the USB keyboard, looks at the screen through QMP and asks the guest over its
serial shell. Covers dwl and dwm in Xwayland, each with its terminal,
btop, hot plug, resizing and a new session.
"""
import asyncio
from pathlib import Path
import os
import re
import socket
import subprocess
import sys
import tempfile
import time

sys.path.append('tests')
import machine
import qmp_input
import vnc

# Window manager: its command in ps, its terminal and the color of its bar.
RICE = os.environ.get('RICE', '') not in ('', '0') # user/rice: a bar with a gap above it
SESSIONS = {'dwl': ('dwl -s', 'foot', '7cc4ff' if RICE else '3d59a1'), 'dwm': ('dwm', 'st', '005577')}
SHIFT = {'>': 'dot', '_': 'minus'}
PLAIN = {' ': 'spc', '/': 'slash', '\n': 'ret', '.': 'dot', '-': 'minus'}


class Guest:
    def __init__(self, disk, tmp, session):
        self.tmp, self.count, self.text, self.session = tmp, 0, '', session
        self.manager, self.terminal, self.color = SESSIONS[session]
        self.log = open(f'build/test-logs/wayland-{session}.log', 'w')
        args = ['qemu-system-aarch64', '-M', 'virt,gic-version=2', '-cpu', 'cortex-a72', '-smp', '4', '-m', '4G',
                '-global', 'virtio-mmio.force-legacy=false', '-device', 'virtio-rng-device', '-display', 'none',
                '-kernel', 'build/kernel.elf', '-append', 'root=/dev/vda autologin' + (' session=dwm' if session == 'dwm' else ''),
                '-serial', f'unix:{tmp}/serial,server=on,wait=off', '-qmp', f'unix:{tmp}/qmp,server=on,wait=off',
                '-vnc', f'unix:{tmp}/vnc', '-device', 'virtio-gpu-device', '-device', 'qemu-xhci,id=xhci',
                '-device', 'usb-kbd', '-device', 'usb-tablet', '-nic', 'none', '-snapshot',
                '-drive', f'file={disk},if=none,format=raw,id=d0', '-device', 'virtio-blk-device,drive=d0']
        self.qemu = subprocess.Popen(machine.command(args))
        self.serial = socket.socket(socket.AF_UNIX)
        for _ in range(100):
            try:
                self.serial.connect(f'{tmp}/serial')
                break
            except OSError:
                time.sleep(.05)
        self.serial.settimeout(.2)

    def read(self, pattern, seconds):
        end = time.monotonic() + seconds
        while not (found := re.search(pattern, self.text, re.S)):
            if time.monotonic() > end:
                raise SystemExit(f'FAIL wayland: no {pattern!r}')
            try:
                data = self.serial.recv(65536).decode(errors='replace').replace('\r', '')
            except TimeoutError:
                continue
            self.log.write(data)
            self.log.flush()
            self.text += data
        self.text = self.text[found.end():]
        return found

    def shell(self, command):
        self.count += 1
        self.serial.sendall(f'{command}; echo "<{self.count}"":$?>"\n'.encode())
        return self.read(rf'":\$\?>"\n(.*?)<{self.count}:\d+>', 20)[1]

    def until(self, what, command, good, seconds=30):
        end = time.monotonic() + seconds
        while not good(out := self.shell(command)):
            if time.monotonic() > end:
                print(out)
                raise SystemExit(f'FAIL wayland: {what}')
            time.sleep(.3)
        print(f'ok {what}')
        return out

    def qmp(self, name, **args):
        async def run():
            reader, writer = await qmp_input.connect(f'{self.tmp}/qmp')
            await qmp_input.execute(reader, writer, name, **args)
            writer.close()
        asyncio.run(run())

    def press(self, *keys):
        frames = [[qmp_input.key(k, True)] for k in keys] + [[qmp_input.key(k, False)] for k in reversed(keys)]
        asyncio.run(qmp_input.inject(f'{self.tmp}/qmp', frames, .02))

    def type(self, text):
        for c in text:
            self.press('shift', SHIFT[c]) if c in SHIFT else self.press(PLAIN.get(c, c))

    def screen(self):
        path = Path(self.tmp) / 'screen.ppm'
        self.qmp('screendump', filename=str(path))
        head, width, height, _, pixels = re.match(rb'(P6)\s+(\d+)\s+(\d+)\s+(\d+)\s(.*)', path.read_bytes(), re.S).groups()
        return int(width), int(height), pixels


def desktop(guest, name):
    wanted = (rf' azura +{guest.manager}', ' cmatrix -b', r' btop\n', r' bash -i\n')
    guest.until(name, 'ps', lambda out: all(re.search(p, out) for p in wanted), 40)
    time.sleep(1.5)


def moving(guest):
    """The bar in its color, many colors, and pictures that change by themselves."""
    width, height, before = guest.screen()
    time.sleep(1)
    after = guest.screen()[2]
    bar = before[:width * 3 * (40 if RICE else 10)]
    assert bar.count(bytes.fromhex(guest.color)) > 1000, 'no bar'
    assert len({before[i:i + 3] for i in range(0, len(before), 3 * 7)}) > 200, 'the screen is empty'
    changed = sum(before[i:i + 3] != after[i:i + 3] for i in range(0, len(before), 3 * 5))
    assert changed > 1000, 'the screen stands still'
    return width, height


def run(disk, session):
    print(f'== {session}')
    with tempfile.TemporaryDirectory() as tmp:
        guest = Guest(disk, tmp, session)
        try:
            guest.read(r'# $', 60)
            desktop(guest, 'session')
            print('ok screen %dx%d' % moving(guest))
            if session == 'dwm':
                ask = 'DISPLAY=:1 xprop -id $(DISPLAY=:1 xprop -root _NET_SUPPORTING_WM_CHECK | sed "s/.* //") _NET_WM_NAME'
                guest.until('window manager', f"su azura -c '{ask}'", lambda out: '= "dwm"' in out, 5)
            guest.type('echo typed >/tmp/first\n')
            guest.until('keyboard', 'cat /tmp/first', lambda out: 'typed' in out, 5)
            guest.press('alt', 'shift', 'ret')
            guest.until('new window', 'ps', lambda out: re.search(rf' {guest.terminal}\n', out), 5)
            time.sleep(1)
            guest.qmp('device_add', driver='usb-kbd', bus='xhci.0', id='second')
            guest.until('udev', 'udevadm info /dev/input/event2', lambda out: 'ID_INPUT_KEYBOARD=1' in out, 5)
            time.sleep(.5)
            guest.type('echo plugged >/tmp/second\n')
            guest.until('hot plug', 'cat /tmp/second', lambda out: 'plugged' in out, 5)
            guest.qmp('device_del', id='second')
            guest.until('unplug', 'ls /dev/input', lambda out: 'event2' not in out, 5)
            asyncio.run(vnc.resize(f'{tmp}/vnc', 1440, 900))
            guest.until('resize', 'cat /sys/class/drm/card0-Virtual-1/modes', lambda out: '1440x900' in out, 5)
            old = re.search(rf'(\d+) azura +{guest.manager}', guest.shell('ps'))[1]
            guest.press('alt', 'shift', 'q')
            guest.until('logout', 'ps', lambda out: not re.search(rf'\b{old} azura', out), 10)
            desktop(guest, 'new session')
            size = moving(guest)
            assert size == (1440, 900), f'{size} after a resize'
        except AssertionError as error:
            raise SystemExit(f'FAIL wayland: {error}')
        finally:
            guest.qemu.kill()
            guest.qemu.wait()


def main(disk):
    Path('build/test-logs').mkdir(parents=True, exist_ok=True)
    for session in SESSIONS:
        run(disk, session)
    print('wayland PASS')


if __name__ == '__main__':
    main(sys.argv[1])
