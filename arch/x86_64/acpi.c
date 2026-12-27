// What the ACPI tables say about interrupt controllers, CPUs, PCI and power.
// machine reads them once. There is no AML interpreter, only a search for the
// package _S5_ with the values for soft-off. button_irq shuts down when the
// power button is pressed, which is also how EC2 stops an instance.
#include <kernel/boot.h>
#include <kernel/irq.h>
#include <kernel/mm.h>
#include <kernel/vfs.h>
#include <arch/cpu.h>
#include "boot.h"

struct table { char signature[4]; uint32_t length; uint8_t revision, sum; char oem[26]; } __attribute__((packed));
_Static_assert(sizeof(struct table) == 36, "ACPI header");

static uint64_t get(const char *p, unsigned bytes)
{
    uint64_t v = 0;
    memcpy(&v, p, bytes);
    return v;
}

static bool sound(const void *p, size_t length)
{
    const uint8_t *b = p;
    uint8_t sum = 0;
    while (length--)
        sum += *b++;
    return !sum;
}

static void madt(struct machine *m, const char *t, unsigned length)
{
    m->apic = get(t + 36, 4);
    for (unsigned i = 44; i + 2 <= length && t[i + 1]; i += (uint8_t)t[i + 1]) {
        const char *e = t + i;
        unsigned kind = e[0], id = kind == 9 ? get(e + 4, 4) : (uint8_t)e[3];
        unsigned flags = kind == 9 ? get(e + 8, 4) : kind ? 0 : get(e + 4, 4);
        if ((kind == 0 || kind == 9) && (flags & 1) && m->cpus < sizeof m->ids / sizeof *m->ids)
            m->ids[m->cpus++] = id;
        else if (kind == 1 && !m->ioapic) {
            m->ioapic = get(e + 4, 4);
            m->ioapic_base = get(e + 8, 4);
        } else if (kind == 2 && e[3] == 4)
            m->uart_gsi = get(e + 4, 4);
        else if (kind == 2 && e[3] == (char)m->sci_gsi) {
            m->sci_low = (e[8] & 3) == 3;
            m->sci_edge = (e[8] >> 2 & 3) == 1;
            m->sci_gsi = get(e + 4, 4);
        }
        else if (kind == 5)
            m->apic = get(e + 4, 8);
    }
}

static void windows(struct machine *m, const char *t, unsigned length)
{
    for (const char *e = t + 44; e + 16 <= t + length && m->nspaces < SPACES; e += 16) {
        unsigned i = m->nspaces++;
        m->space[i].base = get(e, 8);
        m->space[i].segment = get(e + 8, 2);
        m->space[i].first = e[10];
        m->space[i].last = e[11];
    }
    m->ecam = get(t + 44, 8);
    m->buses = (uint8_t)t[55] - (uint8_t)t[54] + 1;
}

static bool number(const char **p, unsigned *v)
{
    switch ((uint8_t)*(*p)++) {
    case 0: *v = 0; return true;
    case 1: *v = 1; return true;
    case 10: *v = (uint8_t)*(*p)++; return true;
    case 11: *v = get(*p, 2); *p += 2; return true;
    }
    return false;
}

// Name (_S5_, Package {a, b, ...})
static void soft_off(struct machine *m, const char *t, unsigned length)
{
    for (const char *p = t + 36; p + 16 <= t + length; p++) {
        if (memcmp(p, "_S5_\x12", 5))
            continue;
        const char *e = p + 5 + ((uint8_t)p[5] >> 6) + 2; // the length and the count
        unsigned a, b;
        if (number(&e, &a) && number(&e, &b)) {
            m->sleep = 1 << 13 | (a & 7) << 10;
            m->sleep_b = 1 << 13 | (b & 7) << 10;
        }
    }
}

static const char *valid(uintptr_t pa)
{
    if (!pa || !translate((uintptr_t)direct(pa)))
        return NULL;
    const char *t = direct(pa);
    const struct table *h = (const void *)t;
    return h->length < sizeof *h || !sound(t, h->length) ? NULL : t;
}

static void fixed(struct machine *m, const char *t, unsigned length)
{
    uint32_t flags = get(t + 112, 4);
    m->smi = get(t + 48, 2);
    m->acpi_on = t[52];
    m->event = get(t + 56, 2);
    m->event_length = (uint8_t)t[88];
    m->pm1a = get(t + 64, 2);
    m->pm1b = get(t + 68, 2);
    m->sci_gsi = get(t + 46, 2);
    m->button = m->event && !(flags & 1 << 4);
    if (length >= 129 && (flags & 1 << 10)) {
        m->reset_kind = t[116];
        m->reset = get(t + 120, 8);
        m->reset_value = t[128];
    }
    uintptr_t wide = length >= 148 ? get(t + 140, 8) : 0;
    const char *code = valid(wide ? wide : get(t + 40, 4));
    if (code)
        soft_off(m, code, ((const struct table *)code)->length);
}

static void look(struct machine *m, uintptr_t pa)
{
    const char *t = valid(pa);
    if (!t)
        return;
    const struct table *h = (const void *)t;
    if (!memcmp(t, "APIC", 4))
        madt(m, t, h->length);
    else if (!memcmp(t, "MCFG", 4) && h->length >= 60)
        windows(m, t, h->length);
    else if (!memcmp(t, "SSDT", 4))
        soft_off(m, t, h->length);
}

const struct machine *machine(void)
{
    static struct machine m;
    static bool known;
    if (known)
        return &m;
    known = true;
    m.uart_gsi = 4;
    m.sci_gsi = 9;
    m.sleep = m.sleep_b = 1 << 13;
    m.reset_kind = 255;
    uintptr_t pa = boot_info_page->rsdp;
    if (!pa || !translate(KBASE + pa) || memcmp(direct(pa), "RSD PTR ", 8))
        return &m;
    const char *root = direct(pa);
    bool wide = root[15] >= 2 && get(root + 24, 8);
    pa = wide ? get(root + 24, 8) : get(root + 16, 4);
    if (!translate(KBASE + pa))
        return &m;
    const struct table *h = direct(pa);
    unsigned size = wide ? 8 : 4;
    if (!sound(h, h->length))
        return &m;
    // The SCI comes first, the MADT may route it differently.
    for (unsigned i = sizeof *h; i + size <= h->length; i += size) {
        const char *t = valid(get((const char *)h + i, size));
        if (t && !memcmp(t, "FACP", 4) && ((const struct table *)t)->length >= 116)
            fixed(&m, t, ((const struct table *)t)->length);
    }
    for (unsigned i = sizeof *h; i + size <= h->length; i += size)
        look(&m, get((const char *)h + i, size));
    return &m;
}

#define BUTTON (1 << 8)
void button_enable(void)
{
    const struct machine *m = machine();
    if (!m->button || !m->pm1a)
        return;
    if (!(inw(m->pm1a) & 1) && m->smi && m->acpi_on)
        outb(m->smi, m->acpi_on);
    for (unsigned i = 0; i < 1000000 && !(inw(m->pm1a) & 1); i++)
        cpu_relax();
    outw(m->event, BUTTON); // forget what happened before
    outw(m->event + m->event_length / 2, BUTTON);
    enable_spi(POWER_VECTOR);
}

void button_irq(void)
{
    const struct machine *m = machine();
    if (!(inw(m->event) & BUTTON))
        return;
    outw(m->event, BUTTON);
    power_button();
}
