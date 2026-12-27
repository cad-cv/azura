# console_login: a new image asks for a first root password and then for a
# login, on the serial console and on the screen. autologin opens a shell.
import json
import machine
import os
from pathlib import Path
import socket
import subprocess as sp
import tempfile
import time
import power


class Screen(power.Console):
    """The console with a framebuffer and a keyboard driven through QMP."""
    def __init__(self, image, sock):
        start = sp.Popen
        extra = ['-device', 'ramfb', '-device', 'virtio-keyboard-device', '-qmp', f'unix:{sock},server,nowait']
        sp.Popen = lambda command, **kw: start(command + machine.command(extra), **kw)
        try:
            super().__init__(image)
        finally:
            sp.Popen = start
        self.path = sock

    def type(self, text):
        names = {'\n': 'ret', ' ': 'spc', '/': 'slash', '-': 'minus'}
        with socket.socket(socket.AF_UNIX) as s:
            s.connect(str(self.path))
            f = s.makefile('rw')

            def call(command, **arguments):
                f.write(json.dumps({'execute': command, 'arguments': arguments}) + '\n')
                f.flush()
                while 'return' not in (reply := json.loads(f.readline())):
                    assert 'error' not in reply, reply
            f.readline()
            call('qmp_capabilities')
            for c in text:
                call('send-key', keys=[{'type': 'qcode', 'data': names.get(c, c)}])
                time.sleep(.15)


def enter(q, name, password, marker):
    q.command(name, 'Password: ')
    return q.command(password, marker)


def serial(image):
    with power.Console(image) as q:
        assert '# ' not in q.read('Choose one.')
        q.read('password: ')
        q.command('first', 'password: ')
        assert '# ' not in q.command('other', 'Choose one.')  # no match, asked again
        q.read('password: ')
        q.command('Secret-77', 'password: ')
        q.command('Secret-77', 'login: ')
        assert 'Login incorrect' in enter(q, 'root', 'wrong', 'login: ')
        enter(q, 'root', 'Secret-77', '# ')
        assert 'uid=0' in q.command('id')
        assert '/dev/console' in q.command('tty')
        q.command('stty raw -echo; adduser -D -s /bin/bash ann; echo ann:pw-of-ann | chpasswd')
        q.command('exit', 'login: ')
        enter(q, 'ann', 'pw-of-ann', '$ ')
        assert 'uid=1' in q.command('id', '$ ')
        assert 'Permission denied' in q.command('cat /etc/shadow', '$ ')
        q.command('exit', 'login: ')
        enter(q, 'root', 'Secret-77', '# ')
        q.command('exec poweroff', None)
    power.clean(image)
    with power.Console(image, 'autologin') as q:
        assert 'login: ' not in q.read()
        assert 'uid=0' in q.command('id')
        q.command('exec poweroff', None)
    power.clean(image)


def screen(image, tmp):
    with Screen(image, tmp / 'qmp') as q:
        assert 'Choose' not in q.read('login: ')
        enter(q, 'root', 'Secret-77', '# ')
        time.sleep(1)
        q.type('ann\n')
        time.sleep(2)
        q.type('pw-of-ann\n')
        for _ in range(5):  # login drops what is typed too early
            time.sleep(1)
            q.type('touch /tmp/seen\n')
            out = q.command('sleep 1; ls -ln /tmp/seen; ps -o user,args | grep fbterm')
            if ' 1000 ' in out:
                break
        assert ' 1000 ' in out and 'fbterm-lite -l' in out, out
        q.command('exec poweroff', None)
    power.clean(image)


def main(tmp):
    image = tmp / 'login.img'
    sp.run(['scripts/mkimg.sh', image, 'build/console.cpio'], check=True, env=dict(os.environ, LOGIN='1'))
    serial(image)
    screen(image, tmp)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as work:
        main(Path(work))
    print('PASS console_login')
