"""One connection to a metadata service, on standard input and output. QEMU
starts it for guestfwd=...-cmd:. Usage: fake_imds.py directory. The directory
holds instance-id and perhaps openssh-key; log collects the requests."""
import hashlib
from pathlib import Path
import sys

root = Path(sys.argv[1])
TOKEN = hashlib.sha256(str(root).encode()).hexdigest()
lines = []
while (line := sys.stdin.buffer.readline().decode().rstrip('\r\n')):
    lines.append(line)
if lines:
    method, path, _ = lines[0].split()
    headers = {k.lower(): v.strip() for k, _, v in (line.partition(':') for line in lines[1:])}
    status, body = 404, ''
    if path == '/latest/api/token':
        good = method == 'PUT' and headers.get('x-aws-ec2-metadata-token-ttl-seconds', '').isdigit()
        status, body = (200, TOKEN) if good else (400, '')
    elif headers.get('x-aws-ec2-metadata-token') != TOKEN:
        status = 401 # no IMDSv1
    else:
        name = {'/latest/meta-data/instance-id': 'instance-id', '/latest/meta-data/local-hostname': 'hostname',
                '/latest/meta-data/public-keys/0/openssh-key': 'openssh-key'}.get(path)
        if name and (root / name).exists():
            status, body = 200, (root / name).read_text()
    with open(root / 'log', 'a') as log:
        log.write(f'{method} {path} {status}\n')
    sys.stdout.write(f'HTTP/1.1 {status} X\r\nContent-Type: text/plain\r\nContent-Length: {len(body)}\r\nConnection: close\r\n\r\n{body}')
    sys.stdout.flush()
