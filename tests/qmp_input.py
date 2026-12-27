# Opt-in QMP keyboard and tablet scripts. inject waits for each QEMU
# acknowledgement and paces the burst against the host monotonic clock.
import asyncio
import json


def key(code, down):
    return dict(type='key', data=dict(down=down, key=dict(type='qcode', data=code)))


async def execute(reader, writer, cmd, **args):
    writer.write(json.dumps(dict(execute=cmd, arguments=args)).encode() + b'\n')
    while True:
        line = await reader.readline()
        if not line:
            raise ConnectionResetError('QEMU is gone')
        response = json.loads(line)
        if 'error' in response:
            raise OSError(response['error'])
        if 'return' in response:
            return


async def connect(path):
    reader, writer = await asyncio.open_unix_connection(str(path))
    await reader.readline()
    await execute(reader, writer, 'qmp_capabilities')
    return reader, writer


async def inject(path, frames, period=0):
    reader, writer = await connect(path)
    try:
        clock = asyncio.get_running_loop().time
        start = clock()
        for i, events in enumerate(frames):
            if period:
                await asyncio.sleep(max(0, start + i * period - clock()))
            await execute(reader, writer, 'input-send-event', events=events)
    except (ConnectionError, json.JSONDecodeError):
        pass  # the guest may finish and quit before the last reply, its own verdict counts
    finally:
        writer.close()
        try:
            await writer.wait_closed()
        except ConnectionError:
            pass
    return b''


def script(path):
    move = [dict(type='abs', data=dict(axis=axis, value=value))
            for axis, value in [('x', 12345), ('y', 23456)]]
    buttons = [dict(type='btn', data=dict(button='left', down=d)) for d in (True, False)]
    shift = [[key(k, d)] for k, d in [('shift', True), ('b', True), ('b', False), ('shift', False)]]
    burst = [[key('c', i % 2 == 0)] for i in range(500)]
    return [(b'remap ready', lambda: inject(path, [[key('a', True)]]), .02),
            (b'release ready', lambda: inject(path, [[key('a', False)]]), .02),
            (b'shift ready', lambda: inject(path, shift), .02),
            (b'tablet ready', lambda: inject(path, [move + buttons[:1], buttons[1:]]), .02),
            (b'burst ready', lambda: inject(path, burst, .002), .02)]


async def type_commands(path):
    codes = [*'echo', 'spc', 'h', 'i', 'ret', *'exit', 'ret']
    await inject(path, [[key(k, d)] for k in codes for d in (True, False)], .01)
    return b''
