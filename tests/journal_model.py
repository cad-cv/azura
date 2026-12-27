# Random filesystem operations and the state they must leave behind.
# Model.lines holds the operations for tests/musl/ext4_recover.c and match() decides
# whether the tree of a volume is a state that a crash may have left.
import random

SECTOR = 512
BLOCK = 8  # sectors


class Model:
    """Files map a path to an inode number, inodes hold (kind, mode, body)."""

    def __init__(self, seed, count):
        self.random = random.Random(seed)
        self.tree, self.inodes, self.serial = {}, {}, 0
        self.lines, self.states, self.syncs = [], [(dict(), dict())], {0}
        # operation -> (inode, first, last) of sectors it changes in place, outside the log
        self.places = {}
        while len(self.lines) < count - 2:
            self.step()
        while len(self.lines) < count:
            self.emit('s')

    def emit(self, kind, a='', b=''):
        self.lines.append(f'{kind} {a} {b}'.rstrip())
        if kind in 'sfv':
            self.syncs.add(len(self.lines))
        self.states.append((dict(self.tree), dict(self.inodes)))

    def inode(self, kind, mode, body):
        self.serial += 1
        self.inodes[self.serial] = (kind, mode, body)
        return self.serial

    def of(self, kind):
        return [p for p, i in self.tree.items() if self.inodes[i][0] == kind]

    def fresh(self):
        folder = self.random.choice([''] + [d + '/' for d in self.of('dir')])
        # Long names fill directory blocks, so that they grow and split.
        return f'{folder}n{len(self.lines) + 1}' + 'x' * self.random.choice([0, 0, 0, 180])

    def drop(self, path):
        ino = self.tree.pop(path)
        if ino not in self.tree.values():
            del self.inodes[ino]

    def touch(self, path):
        self.tree[path] = self.inode('file', 0o644, ())
        self.emit('c', path)
        return path

    def write(self, path, first, count, kind='w'):
        now, ino = len(self.lines) + 1, self.tree[path]
        _, mode, body = self.inodes[ino]
        body = body + (None,) * (first - len(body))
        body = body[:first] + tuple((now, i) for i in range(first, first + count)) + body[first + count:]
        self.inodes[ino] = 'file', mode, body
        self.places[now] = ino, first, first + count
        self.emit(kind, path, f'{first},{count}')

    def truncate(self, path, size):
        now, ino = len(self.lines) + 1, self.tree[path]
        kind, mode, body = self.inodes[ino]
        cut = min(size, len(body))
        self.places[now] = ino, cut, (cut + BLOCK - 1) // BLOCK * BLOCK
        self.inodes[ino] = kind, mode, body[:size] + (None,) * (size - len(body))
        self.emit('t', path, size)

    def erase(self, kind, path, first, count):
        now, ino = len(self.lines) + 1, self.tree[path]
        _, mode, body = self.inodes[ino]
        last = min(first + count, len(body))
        if first < last:
            self.places[now] = ino, first, last
            self.inodes[ino] = 'file', mode, body[:first] + (None,) * (last - first) + body[last:]
        self.emit(kind, path, f'{first},{count}')

    def step(self):
        r, files, dirs, links = self.random, self.of('file'), self.of('dir'), self.of('link')
        kind = r.choices('wWactrRluymdpofsxhzv', [18, 3, 12, 6, 7, 8, 5, 5, 9, 3, 4, 3, 4, 3, 8, 6, 5, 6, 5, 9])[0]
        names = files + links
        if kind in 'watRlpofxhzv' and not files or kind in 'ru' and not names or kind == 'd' and not dirs:
            kind = 'c'
        if len(names) > 60:
            kind = 'u'
        if kind == 'c':
            self.touch(self.fresh())
        elif kind == 'W':
            self.write(self.touch(self.fresh()), 0, r.randint(1, 1500))
        elif kind == 'w':
            path = r.choice(files)
            self.write(path, r.randint(0, len(self.inodes[self.tree[path]][2]) + 40), r.randint(1, 60))
        elif kind == 'v':
            path = r.choice(files)
            size = len(self.inodes[self.tree[path]][2])
            if size:
                first = r.randrange(size)
                self.write(path, first, r.randint(1, min(size - first, 100)), 'v')
        elif kind == 'a':
            path = r.choice(files)
            self.write(path, len(self.inodes[self.tree[path]][2]), r.randint(1, 100))
        elif kind == 't':
            path = r.choice(files)
            self.truncate(path, r.randint(0, len(self.inodes[self.tree[path]][2]) + 50))
        elif kind in 'rR':
            path, to = r.choice(names if kind == 'r' else files), self.fresh() if kind == 'r' else r.choice(names)
            if self.tree.get(to) == self.tree[path]:
                return
            if to in self.tree:
                self.drop(to)
            self.tree[to] = self.tree.pop(path)
            self.emit('r', path, to)
        elif kind == 'x':
            path, to = r.choice(names), r.choice(names)
            self.tree[path], self.tree[to] = self.tree[to], self.tree[path]
            self.emit('x', path, to)
        elif kind in 'hz':
            path = r.choice(files)
            self.erase(kind, path, r.randint(0, len(self.inodes[self.tree[path]][2])), r.randint(1, 80))
        elif kind == 'l':
            path, to = r.choice(files), self.fresh()
            self.tree[to] = self.tree[path]
            self.emit('l', path, to)
        elif kind == 'u':
            path = r.choice(names)
            self.drop(path)
            self.emit('u', path)
        elif kind == 'o':
            path = r.choice(files)
            self.drop(path)
            self.emit('o', path)
        elif kind == 'y':
            path, target = self.fresh(), 'target' * r.choice([1, 3, 20])
            self.tree[path] = self.inode('link', 0o777, target)
            self.emit('y', path, target)
        elif kind == 'm':
            path = self.fresh()
            if path.count('/') > 3:
                return
            self.tree[path] = self.inode('dir', 0o755, None)
            self.emit('m', path)
        elif kind == 'd':
            empty = [d for d in dirs if not any(p.startswith(d + '/') for p in self.tree)]
            if empty:
                path = r.choice(empty)
                self.drop(path)
                self.emit('d', path)
        elif kind == 'p':
            path, mode = r.choice(files), r.randint(0, 0o777) | 0o600
            ino = self.tree[path]
            self.inodes[ino] = ('file', mode, self.inodes[ino][2])
            self.emit('p', path, f'{mode:o}')
        elif kind == 'f':
            self.emit('f', r.choice(files))
        else:
            self.emit('s')

    def spelled(self, body, found, ino, since):
        """Compare sectors. Later writes in place may already show."""
        if len(found) != len(body) * SECTOR:
            return False
        want = b''.join(bytes(SECTOR) if s is None else sector(*s) for s in body)
        if want == found:
            return True
        for i in range(len(body)):
            data = found[i * SECTOR:(i + 1) * SECTOR]
            if data == want[i * SECTOR:(i + 1) * SECTOR]:
                continue
            allowed = [sector(op, i) if self.lines[op - 1][0] in 'wv' else bytes(SECTOR)
                       for op, (n, low, high) in self.places.items() if op > since and n == ino and low <= i < high]
            if data not in allowed:
                return False
        return True

    def same(self, state, tree, since):
        names, inodes = state
        if names.keys() != tree.keys():
            return False
        seen = {}
        for path, ino in names.items():
            kind, mode, body = inodes[ino]
            found = tree[path]
            if found[:2] != (kind, mode) or seen.setdefault(ino, found[3]) != found[3]:
                return False
            if kind == 'link' and body != found[2] or kind == 'file' and not self.spelled(body, found[2], ino, since):
                return False
        return len(set(seen.values())) == len(seen)

    def match(self, tree, acknowledged):
        """The number of operations that survived, or None for a broken state."""
        for i in range(acknowledged, len(self.states)):
            if self.same(self.states[i], tree, i):
                return i
        return None


def sector(op, index):
    return (op.to_bytes(4, 'little') + index.to_bytes(4, 'little')) * (SECTOR // 8)
