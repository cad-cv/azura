# Direct access to an unmounted ext4 image. Volume reads files and trees,
# Log writes jbd2 transactions of every format by hand, as another
# implementation or a crash might have left them.
import struct

PAGE = 4096
MAGIC = 0xc03b3998
DESCRIPTOR, COMMIT, REVOKE = 1, 2, 5
HAS_REVOKE, HAS_64BIT, HAS_CSUM2, HAS_CSUM3 = 1, 2, 8, 16


def table():
    for i in range(256):
        for _ in range(8):
            i = i >> 1 ^ 0x82f63b78 * (i & 1)
        yield i


CRC = list(table())


def crc32c(data, crc=0xffffffff):
    for byte in data:
        crc = CRC[(crc ^ byte) & 255] ^ crc >> 8
    return crc


class Volume:
    def __init__(self, image):
        self.image = image
        self.per_group, self.width = self.number(1024 + 40), self.number(1024 + 88, 2)

    def number(self, at, size=4):
        return int.from_bytes(self.image[at:at + size], 'little')

    def inode(self, ino):
        """The place of an inode in the image."""
        group, index = divmod(ino - 1, self.per_group)
        return self.number(PAGE + group * 32 + 8) * PAGE + index * self.width

    def extents(self, at):
        """(logical, count, start) below a tree node, unwritten ones left out."""
        for i in range(self.number(at + 2, 2)):
            entry = at + 12 + i * 12
            if self.number(at + 6, 2):
                yield from self.extents(self.number(entry + 4) * PAGE)
            elif self.number(entry + 4, 2) <= 32768:
                yield self.number(entry), self.number(entry + 4, 2), self.number(entry + 8)

    def body(self, ino):
        at, data = self.inode(ino), bytearray()
        size = self.number(at + 4) | self.number(at + 108) << 32
        if self.number(at, 2) >> 12 == 0o12 and size < 60:
            return bytes(self.image[at + 40:at + 40 + size])
        for logical, count, start in self.extents(at + 40):
            data += bytes(max(0, logical * PAGE - len(data)))
            data += self.image[start * PAGE:(start + count) * PAGE]
        return bytes(data[:size]) + bytes(max(0, size - len(data)))

    def entries(self, ino):
        data, i = self.body(ino), 0
        while i < len(data):
            target, step, length = struct.unpack_from('<IHB', data, i)
            name = data[i + 8:i + 8 + length].decode()
            if target and name not in ('.', '..'):
                yield name, target
            i += step

    def tree(self, folder):
        """{path: (kind, mode, contents, inode)} below a directory of the root."""
        found = {}

        def walk(ino, prefix):
            for name, child in self.entries(ino):
                mode = self.number(self.inode(child), 2)
                kind = {0o4: 'dir', 0o10: 'file', 0o12: 'link'}[mode >> 12]
                data = None if kind == 'dir' else self.body(child)
                found[prefix + name] = kind, mode & 0o7777, data.decode() if kind == 'link' else data, child
                if kind == 'dir':
                    walk(child, prefix + name + '/')

        walk(dict(self.entries(2))[folder], '')
        return found


class Log:
    """The journal of a volume, made ready for transactions from start on."""

    def __init__(self, image, incompat=HAS_REVOKE, start=1, tid=1):
        volume = Volume(image)
        self.image, self.incompat, self.tid = image, incompat, tid
        self.places = [start + i for _, count, start in volume.extents(volume.inode(8) + 40) for i in range(count)]
        self.super = self.places[0] * PAGE
        self.first, self.last = self.word(20), self.word(16)
        self.position, self.sums = start, incompat & (HAS_CSUM2 | HAS_CSUM3)
        self.seed = crc32c(image[self.super + 48:self.super + 64])
        for at, value in (24, tid), (28, start), (40, incompat):
            self.word(at, value)
        if self.sums:
            image[self.super + 80] = 4
            self.word(252, 0)
            self.word(252, crc32c(image[self.super:self.super + 1024]))
        if start:
            image[1024 + 96] |= 4  # needs recovery

    def word(self, at, value=None):
        at += self.super
        if value is not None:
            self.image[at:at + 4] = value.to_bytes(4, 'big')
        return int.from_bytes(self.image[at:at + 4], 'big')

    def put(self, block):
        at = self.places[self.position] * PAGE
        self.image[at:at + PAGE] = block
        self.position = self.first if self.position + 1 == self.last else self.position + 1

    def sealed(self, body, at=PAGE - 4):
        block = bytearray(body.ljust(PAGE, b'\0'))
        if self.sums:
            block[at:at + 4] = crc32c(block, self.seed).to_bytes(4, 'big')
        return block

    def header(self, kind):
        return struct.pack('>III', MAGIC, kind, self.tid)

    def write(self, blocks, revokes=(), commit=True, damage=None):
        """Append a transaction. commit may be False, damage a bit to flip in the commit block."""
        items, wide = list(blocks.items()), self.incompat & HAS_64BIT
        for first in range(0, len(items), 40):
            part, tags, copies = items[first:first + 40], b'', []
            for i, (number, data) in enumerate(part):
                flags = (2 if i else 0) | (8 if number == part[-1][0] else 0)
                if data[:4] == MAGIC.to_bytes(4, 'big'):
                    data, flags = bytes(4) + data[4:], flags | 1
                copies.append(data)
                total = crc32c(data, crc32c(self.tid.to_bytes(4, 'big'), self.seed)) if self.sums else 0
                if self.incompat & HAS_CSUM3:
                    tags += struct.pack('>IIII', number, flags, 0, total)
                else:
                    tags += struct.pack('>IHH', number, total & 0xffff, flags) + bytes(4 if wide else 0)
                    tags += bytes(2 if self.incompat & HAS_CSUM2 else 0)  # jbd2 pads its version 2 tags
                if not i:
                    tags += self.image[self.super + 48:self.super + 64]
            self.put(self.sealed(self.header(DESCRIPTOR) + tags))
            for data in copies:
                self.put(data)
        if revokes:
            body = b''.join(n.to_bytes(8 if wide else 4, 'big') for n in revokes)
            self.put(self.sealed(self.header(REVOKE) + (16 + len(body)).to_bytes(4, 'big') + body))
        if commit:
            block = self.sealed(self.header(COMMIT), 16)
            if damage is not None:
                block[60 + damage // 8] ^= 1 << damage % 8
            self.put(block)
        self.tid += 1
