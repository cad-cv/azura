# A VNC client that resizes QEMU's display and looks at the cursor shape, the
# two things QMP cannot do.
import asyncio
import struct

RAW, CURSOR, DESKTOP = 0, -239, -308


async def connect(path):
    reader, writer = await asyncio.open_unix_connection(str(path))
    writer.write(await reader.readexactly(12))
    await reader.readexactly((await reader.readexactly(1))[0])
    writer.write(b'\1')  # no authentication
    assert await reader.readexactly(4) == bytes(4)
    writer.write(b'\1')
    head = struct.unpack('>HH16xI', await reader.readexactly(24))
    await reader.readexactly(head[2])
    # 32 bits per pixel, little endian, as in a dumb buffer.
    writer.write(struct.pack('>B3xBBBBHHHBBB3x', 0, 32, 24, 0, 1, 255, 255, 255, 16, 8, 0))
    writer.write(struct.pack('>BxHiii', 2, 3, RAW, CURSOR, DESKTOP))
    return reader, writer, head[0], head[1]


async def rectangles(reader, writer, width, height):
    while True:
        writer.write(struct.pack('>BBHHHH', 3, 0, 0, 0, width, height))
        kind = (await reader.readexactly(1))[0]
        if kind != 0:
            raise ValueError(f'VNC message {kind}')
        count, = struct.unpack('>xH', await reader.readexactly(3))
        for _ in range(count):
            x, y, w, h, encoding = struct.unpack('>HHHHi', await reader.readexactly(12))
            size = {RAW: w * h * 4, CURSOR: w * h * 4 + (w + 7) // 8 * h}.get(encoding, 0)
            data = await reader.readexactly(size)
            if encoding == DESKTOP:
                data = await reader.readexactly(4)
                data += await reader.readexactly(data[0] * 16)
                if not y:  # not an error
                    width, height = w, h
            yield encoding, x, y, w, h, data


async def resize(path, width, height):
    reader, writer, w, h = await connect(path)
    try:
        async with asyncio.timeout(10):
            async for encoding, *_ in rectangles(reader, writer, w, h):
                if encoding == DESKTOP:
                    break
            writer.write(struct.pack('>BxHHBxIHHHHI', 251, width, height, 1, 0, 0, 0, width, height, 0))
            await writer.drain()
            await asyncio.sleep(.2)
    finally:
        writer.close()
    return b''


async def cursor(path, hot_x, hot_y, pixels):
    reader, writer, w, h = await connect(path)
    try:
        async with asyncio.timeout(10):
            async for encoding, x, y, w, h, data in rectangles(reader, writer, w, h):
                if encoding == CURSOR and (x, y, w, h) == (hot_x, hot_y, 64, 64):
                    same = all(a == b for i, (a, b) in enumerate(zip(data, pixels)) if i % 4 != 3)
                    return b'\n' if same else b'x\n'
    except TimeoutError:
        return b'x\n'
    finally:
        writer.close()
