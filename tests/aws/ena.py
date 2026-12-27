# The Elastic Network Adapter against its emulator, build/aws/enadev, which ends
# with a message if the driver breaks the protocol. Both places of the transmit
# queues, transfers in both directions, then three fatal errors of the card.
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import random
import signal
import subprocess as sp
import sys
import tempfile
import threading
import time

from guest import Guest, disk, finish, root

DATA = random.Random(1).randbytes(6 << 20)
SUM = hashlib.md5(DATA).hexdigest()
taken = []  # sums of what guests sent
break_card = None  # called in the middle of each transfer of /break


class Server(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def answer(self, body, middle=lambda: None):
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body[:len(body) // 2])
        middle()
        self.wfile.write(body[len(body) // 2:])

    def do_GET(self):
        self.answer(DATA, *[break_card] * (self.path == '/break'))

    def do_POST(self):
        taken.append(hashlib.md5(self.rfile.read(int(self.headers['Content-Length']))).hexdigest())
        self.answer(b'ok\n')


def card(mode, tmp, image, port):
    where = Path(tempfile.mkdtemp(dir=tmp))
    log = where / 'log'
    with log.open('w') as out, sp.Popen(['build/aws/enadev', where / 'v', where / 'a', where / 'b', mode],
                                        stdout=sp.PIPE, stderr=out) as device:
        try:
            assert device.stdout.readline() == b'ready\n'
            session(mode, where, image, port, device)
            assert device.wait(10) == 0, log.read_text()
        finally:
            device.kill()
            print(log.read_text())
    assert log.read_text().count('broken') == 3


def session(mode, where, image, port, device):
    global break_card
    break_card = lambda: device.send_signal(signal.SIGUSR1)
    with Guest(*disk(image), '-object', 'memory-backend-memfd,id=m0,size=1G,share=on', '-netdev', 'user,id=u0',
               '-netdev', f'dgram,id=n0,local.type=unix,local.path={where}/b,remote.type=unix,remote.path={where}/a',
               '-netdev', 'hubport,hubid=0,id=h0,netdev=u0', '-netdev', 'hubport,hubid=0,id=h1,netdev=n0',
               '-device', '{"driver":"vfio-user-pci","socket":{"type":"unix","path":"%s/v"}}' % where,
               board='q35,memory-backend=m0', cpus=4) as g:
        assert 'ena: 2:af:a2:0:0:1 irq=' in g.read()
        assert '3 packets received' in g.command('ping -c 3 -i .2 -w 10 10.0.2.2')
        get = f'wget -q -O /tmp/f http://10.0.2.2:{port}/%s && md5sum /tmp/f'
        assert SUM in g.command(get % '')
        assert '200 OK' in g.command(
            f'exec 3<>/dev/tcp/10.0.2.2/{port}; printf "POST / HTTP/1.0\\r\\nContent-Length: {len(DATA)}\\r\\n\\r\\n" >&3; '
            'cat /tmp/f >&3; cat <&3; exec 3<&-')
        assert taken.pop() == SUM
        assert device.poll() is None
        for _ in range(3):
            begun = time.monotonic()
            assert SUM in g.command(get % 'break'), mode
            # The driver also gives up on a card that is silent for 10 s.
            assert time.monotonic() - begun < 9, f'{mode}: the fatal event was not seen'
            assert SUM in g.command(get % ''), mode
        assert g.command('dmesg').count('ena: device needs a reset') == 3
        g.off()


def main():
    start = time.monotonic()
    with tempfile.TemporaryDirectory() as tmp, ThreadingHTTPServer(('127.0.0.1', 0), Server) as server:
        threading.Thread(target=server.serve_forever, daemon=True).start()
        image = root(Path(tmp) / 'root.img')
        for mode in ('llq', 'host'):
            card(mode, tmp, image, server.server_port)
        server.shutdown()
    finish('aws_ena', start)


if __name__ == '__main__':
    sys.exit(main())
