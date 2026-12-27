# Build a depth-three sparse file without writing 1.8 GiB of payload.
# mkfs creates the only user inode. Allocate its tree in initialized bitmaps.
import mmap
from struct import pack, pack_into, unpack_from

PAGE = 4096
FAN = 340
COUNT = 4 * FAN * FAN + 1
TOTAL = COUNT + 1361 + 5 + 1


def populate(image):
    with image.open('r+b') as file, mmap.mmap(file.fileno(), 0) as disk:
        def number(offset, fmt='I'):
            return unpack_from('<' + fmt, disk, offset)[0]

        def allocate():
            left = TOTAL
            for group in range(16):
                desc = PAGE + group * 32
                bitmap = number(desc) * PAGE
                free = number(desc + 12, 'H')
                used = min(free, left)
                pack_into('<H', disk, desc + 12, free - used)
                left -= used
                if not used:
                    continue
                for j in range(32768):
                    mask = 1 << (j % 8)
                    if not disk[bitmap + j // 8] & mask:
                        disk[bitmap + j // 8] |= mask
                        yield group * 32768 + j
                        used -= 1
                        if not used:
                            break

        inode = number(PAGE + 8) * PAGE + 11 * number(1024 + 88, 'H')
        if number(inode, 'H') >> 12 != 8 or number(inode + 40, 'H') != 0xf30a:
            raise ValueError('expected /deep at inode 12')
        pack_into('<I', disk, 1024 + 12, number(1024 + 12) - TOTAL)
        pack_into('<I', disk, inode + 4, (2 * COUNT - 1) * PAGE)
        pack_into('<I', disk, inode + 28, TOTAL * 8)
        blocks = allocate()
        entries = []
        for i in range(1, COUNT + 1):
            block = next(blocks)
            if i in (1, COUNT):
                disk[block * PAGE] = 65 if i == 1 else 90
            entries.append(pack('<IHHI', (i - 1) * 2, 1, 0, block))

        def node(items, depth, capacity):
            return pack('<HHHHI', 0xf30a, len(items), capacity, depth, 0) + b''.join(items)

        for depth in range(3):
            parents = []
            for j in range(0, len(entries), FAN):
                block = next(blocks)
                data = node(entries[j:j + FAN], depth, FAN)
                disk[block * PAGE:block * PAGE + len(data)] = data
                parents.append(entries[j][:4] + pack('<II', block, 0))
            entries = parents
        root = node(entries, 3, 4)
        disk[inode + 40:inode + 40 + len(root)] = root
