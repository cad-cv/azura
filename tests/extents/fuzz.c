// Random work on a few files with the ext4 allocator and extent trees of the
// kernel, next to a plain array for each file. After every operation the
// mapping, the tree and all counts must agree, and wherever the kernel may
// sleep a reader must find a whole tree. The image goes to e2fsck afterwards.
// Usage: fuzz image seed steps window [group] ; tests/extents.py runs it.
#include "volume.h"

#define FILES 3
#define NEW (1ul << 62) // expected: any block
#define UNWRITTEN (1ul << 63)
#define BLOCK (NEW - 1)

static struct file_model {
    struct inode node;
    struct ext_inode ext;
    size_t base, *map, mapped, nodes, runs;
} files[FILES];

static size_t window, start_free, *expect;
static unsigned touching; // expect: map after the operation in progress
static struct file_model *busy;
static uint64_t rng;
static char doing[256];
static size_t deepest, full, many, joinable, moved, resumed, most_runs, readers;

void describe(void)
{
    printf("  in %s\n", doing);
}

void stamp(struct inode *n, unsigned what)
{
    (void)n, (void)what;
}

static uint64_t random64(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    return rng ^= rng << 17;
}

static size_t below(size_t n)
{
    return (random64() >> 8) % n;
}

struct span {
    size_t start, len;
};
static struct span *spans;
static size_t span_count, span_room;

static void span(size_t start, size_t len)
{
    if (span_count == span_room)
        spans = realloc(spans, (span_room = span_room * 2 + 64) * sizeof *spans);
    spans[span_count++] = (struct span){start, len};
}

// Walk a tree by its bytes alone. Runs go to one, nodes and runs to span.
static size_t walk(const byte *node, unsigned depth, bool root, size_t from, size_t to, void (*one)(struct run),
                   size_t *nodes)
{
    unsigned count = used(node);
    CHECK(half(node) == 0xf30a && half(node + 6) == depth, "magic %x depth %u, not %u", half(node), half(node + 6),
          depth);
    CHECK(half(node + 4) == (root ? 4 : FAN) && count <= half(node + 4), "%u of %u entries", count, half(node + 4));
    CHECK(count || (root && !depth), "empty node at depth %u", depth);
    struct run last = {0};
    for (unsigned i = 1; i <= count; i++) {
        const byte *e = node + i * 12;
        size_t key = word(e), next = i < count ? word(e + 12) : to;
        CHECK(i > 1 || root || key == from, "node starts at %lu, its parent says %lu", key, from);
        CHECK(key >= from && key < next, "key %lu, bounds %lu to %lu", key, from, next);
        if (depth) {
            size_t child = index_child(e);
            CHECK(child && child < blocks, "child %lu", child);
            span(child, 1);
            ++*nodes;
            walk(peek(child), depth - 1, false, key, next, one, nodes);
            continue;
        }
        struct run r = tree_run(e);
        CHECK(r.len && r.len <= 32768 && ends(r) <= next, "run %lu+%u before %lu", key, r.len, next);
        CHECK(r.start && r.start + r.len <= blocks, "run at %lu+%u", r.start, r.len);
        joinable += last.len && ends(last) == key && last.start + last.len == r.start &&
                    last.unwritten == r.unwritten && last.len + r.len <= 32768u - r.unwritten;
        last = r;
        span(r.start, r.len);
        one(r);
    }
    return count;
}

static struct file_model *seeing;
static size_t cursor, seen, seen_runs;
static const size_t *want;
static unsigned often = 6; // one of so many chances to read is taken
static bool loose; // the operation goes on: old or new

static bool fits(size_t is, size_t old, size_t new)
{
    return is == old || (new &NEW ? is && (is & UNWRITTEN) == (new &UNWRITTEN) : is == new) ||
           // Reserved first and written later, or the other way round.
           (loose && is && !old && (new &NEW));
}

static void compare(size_t logical, size_t is)
{
    size_t old = seeing->map[logical], new = want ? want[logical] : old;
    if (!loose)
        old = new;
    CHECK(fits(is, old, new), "block %lu of file %ld is at %lx, expected %lx%s%lx", logical + seeing->base,
          seeing - files, is, new, loose ? " or " : ", before ", seeing->map[logical]);
}

static void mapped(struct run r)
{
    CHECK(r.logical >= seeing->base && ends(r) <= seeing->base + window, "run %lu+%u is outside", r.logical, r.len);
    size_t at = r.logical - seeing->base;
    while (cursor < at)
        compare(cursor++, 0);
    for (unsigned i = 0; i < r.len; i++)
        compare(cursor++, (r.start + i) | (r.unwritten ? UNWRITTEN : 0));
    seen += r.len;
    seen_runs++;
}

static void look(struct file_model *f, const size_t *expected, bool between)
{
    size_t nodes = 0;
    const byte *root = f->ext.root;
    seeing = f;
    want = expected;
    loose = between;
    cursor = seen = seen_runs = 0;
    walk(root, half(root + 6), true, 0, SIZE_MAX, mapped, &nodes);
    while (cursor < window)
        compare(cursor++, 0);
    if (!between) {
        f->mapped = seen;
        f->nodes = nodes;
        f->runs = seen_runs;
        if (half(root + 6) > deepest)
            deepest = half(root + 6);
        if (seen_runs > most_runs)
            most_runs = seen_runs;
        CHECK(f->ext.sectors == (seen + nodes) * 8, "%lu sectors for %lu blocks and %lu nodes", f->ext.sectors, seen,
              nodes);
    }
}

static int by_start(const void *a, const void *b)
{
    size_t x = ((const struct span *)a)->start, y = ((const struct span *)b)->start;
    return x < y ? -1 : x > y;
}

static void disjoint(void)
{
    qsort(spans, span_count, sizeof *spans, by_start);
    for (size_t i = 0; i < span_count; i++) {
        size_t end = spans[i].start + spans[i].len;
        CHECK(!i || spans[i - 1].start + spans[i - 1].len <= spans[i].start, "block %lu is used twice", spans[i].start);
        // First, last and some block of every run. The counts cover the others.
        CHECK(taken(spans[i].start) && taken(end - 1) && taken(spans[i].start + below(spans[i].len)),
              "blocks %lu to %lu are in use, but free", spans[i].start, end);
    }
}

// Somebody reads the file while an operation on it waits for the disk.
static void reader(void)
{
    if (!busy || below(many ? 100 * often : often))
        return;
    readers++;
    span_count = 0;
    look(busy, expect, true);
    disjoint();
}

static void settle(void)
{
    busy = NULL;
    volume_quiet();
    span_count = 0;
    size_t total = 0;
    bool all = !below(10);
    for (unsigned i = 0; i < FILES; i++) {
        if (all || i == touching) // the others should not have changed
            look(&files[i], &files[i] == &files[touching] ? expect : NULL, false);
        total += files[i].mapped + files[i].nodes;
    }
    disjoint();
    CHECK(free_blocks == start_free - total, "%lu free, %lu in files, %lu at first", free_blocks, total, start_free);
}

// The files got new blocks where the array only knows that there must be some.
static void learn_run(struct run r)
{
    for (unsigned i = 0; i < r.len; i++)
        seeing->map[r.logical - seeing->base + i] = (r.start + i) | (r.unwritten ? UNWRITTEN : 0);
}

static void learn(struct file_model *f)
{
    size_t nodes = 0;
    seeing = f;
    memset(f->map, 0, window * sizeof *f->map);
    span_count = 0;
    walk(f->ext.root, half(f->ext.root + 6), true, 0, SIZE_MAX, learn_run, &nodes);
}

static void prepare(struct file_model *f, bool carve)
{
    touching = f - files;
    memcpy(expect, f->map, window * sizeof *expect);
    busy = f;
    all_logged = carve && (f->node.mode & 0170000) == DIR;
}

static void finish(struct file_model *f)
{
    settle();
    learn(f);
}

enum kind { RESERVE, WRITE, PUNCH, KEEP, TRIM };

static const char *const names[] = {"reserve", "write", "punch", "keep", "trim"};

// Once after another, as long as the operation returns 1.
static int operate(struct file_model *f, enum kind kind, size_t first, size_t last)
{
    size_t from = first, to = last;
    int err;
    bool again = false;
    budget = below(3) ? 1 + below(60) + f->runs / 8 : 100000;
    for (unsigned round = 0;; round++) {
        snprintf(doing, sizeof doing, "%s file %ld, %lu to %lu, round %u budget %u free %lu", names[kind], f - files,
                 first, last, round, budget, free_blocks);
        size_t old_from = from, old_to = to;
        prepare(f, kind > WRITE);
        // What it may do at most. Afterwards the cursor tells how far it came.
        for (size_t i = from - f->base; i < window && i < to - f->base; i++)
            if (kind == RESERVE || kind == WRITE)
                expect[i] = !expect[i]      ? NEW | (kind == RESERVE ? UNWRITTEN : 0)
                            : kind == WRITE ? expect[i] & ~UNWRITTEN
                                            : expect[i];
            else
                expect[i] = kind == KEEP && expect[i] ? expect[i] | UNWRITTEN : 0;
        if (kind <= WRITE)
            err = ext_edit(&f->node, &from, last, kind == RESERVE);
        else
            err = ext_carve(&f->node, first, &to, kind == KEEP);
        CHECK(err == 0 || err == 1 || err == -28 || err == -27, "error %d", err);
        CHECK(from >= old_from && from <= last && to <= old_to && to >= first, "cursor %lu %lu", from, to);
        if (err)
            for (size_t i = 0; i < window; i++)
                if (kind <= WRITE ? i + f->base >= from : i + f->base < to)
                    expect[i] = f->map[i];
        CHECK(err != 1 || from > old_from || to < old_to, "no progress");
        finish(f);
        resumed += err == 1;
        if (err == -28) {
            full++;
            CHECK(kind != TRIM, "trim needs space");
            if (!again && volume_waiting()) {
                again = true;
                volume_commit();
                continue;
            }
            CHECK(free_blocks < 3 + FAN || volume_waiting(), "no space with %lu free", free_blocks);
        }
        if (err != 1)
            return err;
        volume_commit();
    }
}

static void append(struct file_model *f, size_t first, unsigned count)
{
    snprintf(doing, sizeof doing, "append file %ld, %lu count %u free %lu", f - files, first, count, free_blocks);
    prepare(f, false);
    budget = 100000;
    size_t end = first - f->base + count;
    bool behind = true;
    for (size_t i = first - f->base; i < window; i++) {
        behind &= !f->map[i];
        if (i < end)
            expect[i] = expect[i] ? expect[i] : NEW;
    }
    struct ext_inode before = f->ext;
    int got = ext_append(&f->node, first, count);
    CHECK(got == -28 || got == -27 || (got >= 0 && (unsigned)got <= count && got <= 32768), "append returned %d", got);
    CHECK(got <= 0 || behind, "append in the middle");
    CHECK(got || !behind, "append refused");
    for (size_t i = first - f->base; i < window; i++)
        if (got < 0 || i >= first - f->base + got)
            expect[i] = f->map[i];
    finish(f);
    if (got == -28)
        full++;
    // Callers that do not store the inode then would lose the tree.
    if (got == -28 && memcmp(before.root, f->ext.root, 60))
        moved++;
}

// Many single blocks before the next look, for trees with thousands of runs.
static void scatter(struct file_model *f, bool fill)
{
    unsigned tries = below(800), skip = 2 + below(2), kind = below(3);
    size_t from = below(window), width = below(2) ? window - from : 1 + below(window - from);
    bool upwards = !below(3);
    snprintf(doing, sizeof doing, "%s file %ld, %u times 1 in %u from %lu+%lu kind %u free %lu",
             fill ? "fill" : "riddle", f - files, tries, skip, f->base + from, width, kind, free_blocks);
    prepare(f, !fill);
    budget = 100000;
    often = 200;
    for (unsigned i = 0; i < tries; i++) {
        size_t at = (upwards ? from + i * skip : from + below(width)) / skip * skip;
        if (at >= window)
            break;
        size_t first = f->base + at, last = first + 1, old = expect[at];
        if (fill)
            expect[at] = !old ? NEW | (kind ? UNWRITTEN : 0) : kind ? old : old & ~UNWRITTEN;
        else
            expect[at] = kind || !old ? 0 : old | UNWRITTEN;
        struct ext_inode before = f->ext;
        int err = fill ? ext_edit(&f->node, &first, last, kind) : ext_carve(&f->node, first, &last, !kind);
        if (err) {
            CHECK(err == -28 || err == -27, "error %d", err);
            expect[at] = old;
            full++;
            moved += !!memcmp(before.root, f->ext.root, 60);
            break;
        }
    }
    often = 6;
    finish(f);
}

// Leave just a few blocks free, so that a tree fails to grow halfway.
static void squeeze(struct file_model *f)
{
    struct file_model *g = &files[(f - files + 1) % FILES];
    if (operate(g, RESERVE, g->base, g->base + window) != -28)
        return;
    volume_commit();
    if (below(2))
        operate(f, TRIM, f->base, SIZE_MAX);
    if (operate(g, RESERVE, g->base, g->base + window) != -28)
        return;
    volume_commit();
    for (unsigned i = 1 + below(6); i--;) {
        size_t at = below(window);
        operate(g, PUNCH, g->base + at, g->base + at + 1);
    }
    volume_commit();
    scatter(f, true);
    volume_commit();
    operate(g, TRIM, g->base + below(window / 2), SIZE_MAX);
}

static size_t some_length(unsigned style)
{
    switch (style) {
    case 0: return 1;
    case 1: return 1 + below(8);
    case 2: return 1 + below(400);
    default: return 1 + below(window < 70000 ? window : 70000);
    }
}

static void work(unsigned *style, unsigned *mood)
{
    struct file_model *f = &files[below(FILES)];
    if (!below(200))
        *style = below(4);
    if (!below(300))
        *mood = below(4);
    if (free_blocks < window * 2 && !below(50))
        return squeeze(f);
    if (*mood == 2 && !below(5))
        return scatter(f, below(4));
    if (*mood == 1 && !below(30))
        return scatter(f, false);
    size_t len = some_length(*style), at = below(window);
    if (len > window - at)
        len = window - at;
    size_t first = f->base + at, last = first + len;
    unsigned dice = below(100);
    // Moods grow, shrink, fill every other block, or do anything.
    unsigned grow = (unsigned[]){75, 25, 90, 50}[*mood];
    if (dice < grow) {
        if (*mood == 2)
            first = f->base + at / 2 * 2, last = first + 1;
        unsigned how = below(10);
        if (how < 3) {
            size_t end = window;
            while (end && !f->map[end - 1])
                end--;
            end += below(3) ? 0 : below(4);
            if (end < window)
                append(f, f->base + end, len < window - end ? len : window - end);
            else
                append(f, first, len);
        } else
            operate(f, how < 6 ? RESERVE : WRITE, first, last);
    } else if (below(60))
        operate(f, below(3) ? PUNCH : KEEP, first, last);
    else
        operate(f, TRIM, below(4) ? first : f->base, SIZE_MAX);
    size_t count, real = 0;
    if (!below(8)) {
        CHECK(!ext_mapped(&f->node, first, last, &count), "ext_mapped");
        for (size_t i = first; i < last; i++)
            real += !!f->map[i - f->base];
        CHECK(count == real, "ext_mapped says %lu, not %lu", count, real);
        volume_quiet();
    }
    if (!below(3))
        volume_commit();
}

static void make(struct file_model *f, size_t goal)
{
    size_t ino;
    unsigned count = 1;
    CHECK(!ext_take(true, false, goal, &ino, &count), "no inode");
    f->node = (struct inode){.ino = ino,
                             .mode = REG | 0644,
                             .links = 1,
                             .ext = &f->ext,
                             .times = {1700000000, 0, 1700000000, 0, 1700000000, 0}};
    f->ext = (struct ext_inode){.node = &f->node, .flags = 0x80000};
    put16(f->ext.root, 0xf30a);
    put16(f->ext.root + 4, 4);
    byte *raw = ext_raw(ino);
    memset(raw, 0, inode_size);
    if (inode_size > 128)
        put16(raw + 128, 32);
    block_log(raw);
    printf("inode %lu\n", ino);
}

// How many runs a file can have if they come in random order.
static void capacity(size_t steps)
{
    struct file_model *f = &files[0];
    size_t runs = 0, tries = 0;
    int err = 0;
    budget = -1;
    for (; tries < steps && !err; tries++) {
        size_t first = f->base + below(1ul << 30) * 2, next = first;
        if (!(err = ext_edit(&f->node, &next, first + 1, true)))
            runs++;
        volume_quiet();
        if (tries % 1024 == 0)
            volume_commit();
    }
    printf("random runs until error %d: %lu\n", err, runs);
}

int main(int argc, char **argv)
{
    if (argc < 5)
        return 2;
    rng = atol(argv[2]) * 0x9e3779b97f4a7c15ull | 1;
    size_t steps = atol(argv[3]);
    window = atol(argv[4]);
    many = window > 20000;
    volume_open(argv[1]);
    size_t group = argc > 5 ? atol(argv[5]) : 0;
    volume_audit();
    for (unsigned i = 0; i < FILES; i++) {
        make(&files[i], (group + (group ? i * 7 : 0)) * per_group + (group ? 0 : 11));
        // One file ends at the last possible block.
        if (i == 2) // e2fsck shall see a plain file
            files[i].node.mode = DIR | 0755;
        files[i].base = i == 1 ? UINT32_MAX - window : i * 1000ul;
        files[i].map = calloc(window, sizeof(size_t));
    }
    expect = calloc(window, sizeof *expect);
    start_free = free_blocks;
    on_sleep = reader;
    unsigned style = many ? 3 : 1, mood = 0;
    if (argc > 6) {
        capacity(steps);
        exit(0);
    }
    for (step = 0; step < steps; step++) {
        work(&style, &mood);
        if (step % 4096 == 0)
            volume_audit();
    }
    on_sleep = NULL;
    size_t checked = volume_audit();
    for (unsigned i = 0; i < FILES; i++) {
        struct file_model *f = &files[i];
        f->node.mode = REG | 0644;
        f->node.size = (f->base + window) * PAGE_SIZE;
        CHECK(!ext_store(&f->node), "store");
    }
    span_count = 0;
    for (unsigned i = 0; i < FILES; i++) {
        look(&files[i], NULL, false);
        printf("file %u depth %u runs %lu nodes %lu\n", files[i].node.ino, half(files[i].ext.root + 6), files[i].runs,
               files[i].nodes);
    }
    size_t top = 0;
    for (size_t i = 0; i < span_count; i++)
        top = spans[i].start > top ? spans[i].start : top;
    printf("%lu steps, %lu readers, %lu resumed, %lu full, depth %lu, up to %lu runs, %lu joinable, %lu moved, %lu "
           "groups, top block %lu\n",
           steps, readers, resumed, full, deepest, most_runs, joinable, moved, checked, top);
    volume_close();
    for (unsigned i = 0; i < FILES; i++)
        free(files[i].map);
    free(expect);
    free(spans);
    printf("done\n");
    return 0;
}
