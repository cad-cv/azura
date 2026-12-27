// The admin queue of the network card in enadev.c: features, creation and
// deletion of queues, statistics.
#include "enadev.h"
#include <stdio.h>

static unsigned feature(unsigned id, u8 *out)
{
    switch (id) {
    case 1:
        put32(out, 1);
        put32(out + 4, 10);
        put32(out + 8, 1u << 1 | 1u << 2 | (only_llq ? 1u << 4 : 0) | 1u << 11 | 1u << 14 | 1u << 26 | 1u << 28);
        put32(out + 16, 48);
        put32(out + 20, 48);
        memcpy(out + 24, "\x02\xaf\xa2\x00\x00\x01", 6);
        put32(out + 32, 9216);
        return 0;
    case 2: { // queues
        u32 v[] = {QUEUES / 2, 1024, QUEUES / 2, 1024, 0, 0, 96, 17 << 0 | 17 << 16};
        memcpy(out, v, sizeof v);
        return 0;
    }
    case 4:
        if (!only_llq)
            return 3;
        put32(out, QUEUES / 2);
        put32(out + 4, 1024);
        put16(out + 8, 1);  // inline headers
        put16(out + 12, 1); // entries of 128 bytes
        put16(out + 16, 2); // two descriptors in front of the header
        put16(out + 20, 2); // several descriptors per entry
        put16(out + 28, 1); // every packet brings its metadata
        return 0;
    case 11: return 0; // no offloads
    case 26:
        put32(out, 1 << 0 | 1 << 1 | 1 << 4); // link, fatal errors and keep alive
        put32(out + 4, groups);
        return 0;
    default: return 3;
    }
}

static unsigned set_feature(unsigned id, const u8 *in)
{
    switch (id) {
    case 4:
        if (get16(in + 10) != 1 || get16(in + 14) != 1 || get16(in + 18) != 2 || get16(in + 22) != 2)
            die("LLQ configuration %x %x %x %x", get16(in + 10), get16(in + 14), get16(in + 18), get16(in + 22));
        if (!(get16(in + 28) & 1))
            die("LLQ without its accelerated mode, flags %x", get16(in + 28));
        return 0;
    case 14: return get32(in) > 9216 ? 5 : 0;
    case 26: groups = get32(in + 4); return 0;
    case 28:
        if (get64(in)) {
            const u8 *info = (const u8 *)dma(get64(in), 256);
            fprintf(stderr, "[enadev] host os=%u kernel='%.32s' driver=%#x spec=%#x\n", get32(info),
                    (const char *)info + 136, get32(info + 172), get16(info + 184));
            host_info = get32(info) && get16(info + 184);
        }
        return 0;
    default: return 3;
    }
}

static unsigned create_sq(const u8 *in, u8 *out)
{
    unsigned i = 0, policy = get16(in + 6) & 15, depth = get16(in + 10), cq = get16(in + 8);
    bool tx = in[4] >> 5 == 1;
    while (i < QUEUES && sqs[i].used)
        i++;
    if (i == QUEUES || cq >= QUEUES || !cqs[cq].used || !depth || (depth & (depth - 1)) || depth > 1024)
        return 5;
    if (!(get16(in + 6) & 0x100))
        die("queue is not contiguous, policy %#x", get16(in + 6));
    if (!tx && depth < 128)
        die("receive ring of %u, real devices stall below 128", depth);
    if (tx && only_llq && policy != 3)
        die("transmit queue in host memory, newer instances never fetch it");
    sqs[i] = (struct sq){true, tx, policy == 3, depth, 0, 0, cq, 1, get64(in + 12) & 0xffffffffffff, i * 0x20000};
    if (!sqs[i].llq)
        dma(sqs[i].base, depth * 16);
    put16(out, i);
    put32(out + 4, SQ_DOORBELL + 4 * i);
    put32(out + 8, sqs[i].memory);
    return 0;
}

static unsigned create_cq(const u8 *in, u8 *out)
{
    unsigned i = 0, depth = get16(in + 6), size = (in[5] & 31) * 4;
    while (i < QUEUES && cqs[i].used)
        i++;
    if (i == QUEUES || (size != 8 && size != 16) || !depth || (depth & (depth - 1)) || depth > 1024)
        return 5;
    if ((in[4] >> 5 & 1) && get32(in + 8) >= VECTORS)
        die("completion queue with vector %u", get32(in + 8));
    if (!host_info)
        die("queues before the host information");
    cqs[i] = (struct cq){true, in[4] >> 5 & 1, get32(in + 8), depth, 0, size, 1, get64(in + 12) & 0xffffffffffff};
    dma(cqs[i].base, depth * size); // must be RAM
    put16(out, i);
    put16(out + 2, depth);
    put32(out + 4, CQ_NODE + 4 * i);
    put32(out + 12, CQ_UNMASK + 4 * i);
    return 0;
}

void commands(unsigned tail)
{
    unsigned depth = regs[0x18 / 4] & 0xffff, answers = regs[0x28 / 4] & 0xffff;
    if (!depth || !answers)
        die("admin doorbell without queues");
    for (; admin.head != (tail & 0xffff); admin.head = (admin.head + 1) & 0xffff) {
        const u8 *in = (const u8 *)dma(((u64)regs[0x14 / 4] << 32 | regs[0x10 / 4]) + admin.head % depth * 64, 64);
        u8 *to = (u8 *)dma(((u64)regs[0x24 / 4] << 32 | regs[0x20 / 4]) + admin.tail % answers * 64, 64), out[64] = {0};
        if ((in[3] & 1) != !(admin.head / depth & 1))
            die("admin command %u has the wrong phase", in[2]);
        unsigned status, id = get16(in + 4);
        switch (in[2]) {
        case 1: status = create_sq(in, out + 8); break;
        case 2: status = id < QUEUES && sqs[id].used ? sqs[id].used = false, 0 : 5; break;
        case 3: status = create_cq(in, out + 8); break;
        case 4: status = id < QUEUES && cqs[id].used ? cqs[id].used = false, 0 : 5; break;
        case 8: status = feature(in[17], out + 8); break;
        case 9: status = set_feature(in[17], in + 20); break;
        case 11:
            for (unsigned i = 0; i < 4; i++)
                put64(out + 8 + 8 * i, stats[i]);
            status = 0;
            break;
        default: status = 3;
        }
        memcpy(to + 4, out + 4, 60);
        u32 word = (get16(in) & 0xfff) | status << 16 | (admin.tail / answers & 1 ? 0 : 1u << 24);
        __atomic_store_n((u32 *)to, word, __ATOMIC_RELEASE);
        admin.tail++;
        if (!(regs[0x4c / 4] & 1))
            interrupt(0);
    }
}
