# Boot dual-stack ash with private HTTP and TLS fixtures. Check both
# trust failures and the read-only ext4 resolver with a non-default lease.
import asyncio
import machine
from pathlib import Path
import ssl
import subprocess
import tempfile
import sys

BASE = ['qemu-system-aarch64', '-M', 'virt,gic-version=2', '-cpu', 'cortex-a72',
        '-m', '1G', '-nographic', '-monitor', 'none', '-serial', 'stdio',
        '-global', 'virtio-mmio.force-legacy=false', '-device', 'virtio-rng-device',
        '-kernel', 'build/kernel.elf', '-device', 'virtio-net-device,netdev=n0']


async def guest(extra, commands):
    proc = await asyncio.create_subprocess_exec(*machine.command([*BASE, *extra]), stdin=asyncio.subprocess.PIPE,
        stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.STDOUT)
    try:
        for command, markers in [('', ['Azura']), *commands]:
            if command:
                proc.stdin.write(command.encode() + b'\n')
            result = (await proc.stdout.readuntil(b'# ')).decode(errors='replace')
            print(result, flush=True)
            for marker in markers:
                assert marker in result, marker
        proc.stdin.write(b'poweroff -nf\n')
        rest = await proc.stdout.read()
        assert b'PANIC' not in rest and await proc.wait() == 0
    finally:
        if proc.returncode is None:
            proc.kill()
            await proc.wait()


async def secure(root):
    key, cert = root/'key.pem', root/'cert.pem'
    subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '1',
                    '-keyout', key, '-out', cert, '-subj', '/CN=gateway.test',
                    '-addext', 'subjectAltName=DNS:gateway.test'], check=True, stderr=subprocess.PIPE)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(cert, key)

    async def serve(reader, writer):
        try:
            await reader.readuntil(b'\r\n\r\n')
            body = b'tls-body\n' if writer.get_extra_info('ssl_object') else cert.read_bytes()
            writer.write(b'HTTP/1.0 200 OK\r\nContent-Length: %d\r\n\r\n' % len(body) + body)
            await writer.drain()
        finally:
            writer.close()

    async with await asyncio.start_server(serve, '127.0.0.1', 19084), \
            await asyncio.start_server(serve, '127.0.0.1', 19085, ssl=ctx):
        await guest(['-netdev','user,id=n0','-append','net=dual'], [
            ('wget -O /tmp/root http://gateway.test:19084/', ['saved']),
            ('wget -O - https://gateway.test:19085/; echo $?', ['verification failed', '\n1\r']),
            ('wget --ca-certificate /tmp/root -O - https://gateway.test:19085/; echo $?',
             ['tls-body', '\n0\r']),
            ('wget --ca-certificate /tmp/root -O - https://10.0.2.2:19085/; echo $?',
             ['verification failed', '\n1\r']),
            ('httpd -p 18090; wget -O - http://127.0.0.1:18090/etc/hosts', ['localhost virt']),
            ('ip link set dev eth0 mtu 1400; ifconfig eth0', ['MTU:1400']),
            ('ip link set dev eth0 down; ifconfig eth0; ip link set eth0 up; echo $?',
             ['BROADCAST MULTICAST', '\n0\r']),
            ('ip addr replace 10.0.2.20/24 dev eth0; ifconfig eth0', ['inet addr:10.0.2.20']),
            ('ip route replace default via 10.0.2.4; route -n', ['0.0.0.0         10.0.2.4']),
            ('ip addr add fd01::23/64 dev eth0; cat /proc/net/if_inet6',
             ['fd010000000000000000000000000023']),
            ('ip addr del fd01::23/64 dev eth0; echo $?', ['\n0\r']),
        ])


async def echo6(reader, writer):
    try:
        writer.write(await reader.readline())
        await writer.drain()
    finally:
        writer.close()


async def disk(root):
    async with await asyncio.start_server(echo6, '::1', 19086):
        await mounts(root)


async def mounts(root):
    image = root/'root.img'
    subprocess.run(['scripts/mkimg.sh', image, 'build/console.cpio'], check=True)
    for mode in ['ro','rw']:
        await guest(['-netdev','user,id=n0,dns=10.0.2.9', '-append',f'root=/dev/vda {mode} net=dual',
                     '-drive',f'file={image},format=raw,if=none,id=d0',
                     '-device','virtio-blk-device,drive=d0'], [
            ('dmesg', [f'root=/dev/vda {mode}', 'dns=10.0.2.9']),
            ('cat /etc/resolv.conf', ['nameserver 10.0.2.9']),
            ('sleep 4; cat /proc/net/if_inet6', ['fe80', 'fec0', 'eth0']),
            ('echo fromv6 | nc fec0::2 19086', ['\nfromv6\r']),
        ])
        subprocess.run(['e2fsck', '-fn', image], check=True)


case = sys.argv[1]
with tempfile.TemporaryDirectory() as tmp:
    asyncio.run(asyncio.wait_for((disk if case == 'netdisk' else secure)(Path(tmp)), 30))
print('PASS', case)
