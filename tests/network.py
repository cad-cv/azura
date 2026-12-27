# Local-only QEMU fixtures. services owns all host sockets for one boot, or
# shared for all guests of a parallel run, which find AZURA_SERVICES set.
# The forwarded request is triggered by a guest readiness marker.
# Nothing connects to the ssh port, so QEMU picks a free one and a guest
# started by run-disk cannot block the suite.
import asyncio
import contextlib
import errno
import os
import resource
import socket
import struct
import threading

ARGS = ['-netdev', 'user,id=n0,hostfwd=tcp::0-:22,hostfwd=tcp::8080-:8080',
        '-device', 'virtio-net-device,netdev=n0']


class Echo(asyncio.DatagramProtocol):
    def connection_made(self, transport):
        self.transport = transport

    def datagram_received(self, data, addr):
        self.transport.sendto(data, addr)


async def serve(reader, writer):
    try:
        port = writer.get_extra_info('sockname')[1]
        if port == 19081:
            await reader.readuntil(b'\r\n\r\n')
            writer.write(b'HTTP/1.0 200 OK\r\nContent-Length: 8\r\n\r\noffline\n')
        elif port == 19082:
            await reader.read(1024)
            writer.get_extra_info('socket').setsockopt(
                socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('ii', 1, 0))
        else:
            while data := await reader.read(65536):
                writer.write(data)
                await writer.drain()
    finally:
        writer.close()


async def forwarded(port):
    reader, writer = await asyncio.open_connection('127.0.0.1', port)
    try:
        writer.write(b'forward')
        if await reader.readexactly(7) != b'forward':
            return b'x\n'
        return b'y\n'
    finally:
        writer.close()


@contextlib.asynccontextmanager
async def services():
    if os.environ.get('AZURA_SERVICES'):
        yield
        return
    async with contextlib.AsyncExitStack() as stack:
        for port in (19080, 19081, 19082):
            await stack.enter_async_context(await asyncio.start_server(serve, '127.0.0.1', port))
        transport, _ = await asyncio.get_running_loop().create_datagram_endpoint(
            Echo, local_addr=('127.0.0.1', 19080))
        stack.callback(transport.close)
        yield


@contextlib.contextmanager
def shared():
    """Serve every guest that starts meanwhile, from a thread."""
    async def main():
        nonlocal stop, loop
        stop, loop = asyncio.Event(), asyncio.get_running_loop()
        try:
            async with services():
                ready.set()
                await stop.wait()
        finally:
            ready.set()

    def run():
        try:
            asyncio.run(main())
        except OSError as error:
            failure.append(error)

    stop = loop = None
    ready, failure = threading.Event(), []
    _, most = resource.getrlimit(resource.RLIMIT_NOFILE)
    resource.setrlimit(resource.RLIMIT_NOFILE, (min(most, 65536), most))
    thread = threading.Thread(target=run)
    thread.start()
    ready.wait()
    if failure:
        raise SystemExit(f'The servers for the network tests did not start: {failure[0]}')
    os.environ['AZURA_SERVICES'] = '1'
    try:
        yield
    finally:
        del os.environ['AZURA_SERVICES']
        loop.call_soon_threadsafe(stop.set)
        thread.join()


def free_port():
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        return s.getsockname()[1]


async def guest(boot, name, command, output, timeout):
    if name.endswith(("_inetdual", "_inetabsent")):
        command = command + ["-append", "net=dual"]
    if name.endswith("_inetabsent"):
        return await boot(command, output, [], timeout)
    port = free_port()
    script = [(b'forward ready', lambda: forwarded(port), 0)] if name.endswith('_inet') else []
    for tries in range(600):  # a run in another worktree may hold the ports
        try:
            async with services():
                return await boot(command + [a.replace('::8080-', f'::{port}-') for a in ARGS], output, script, timeout)
        except OSError as error:
            if error.errno != errno.EADDRINUSE or tries == 599:
                raise
        await asyncio.sleep(0.1)
