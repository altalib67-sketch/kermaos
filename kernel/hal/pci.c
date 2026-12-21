/*
 * pci.c — PCI configuration space access and device discovery
 */

#include "../ke/spinlock.h"
#include "pci.h"
#include "../arch/x86_64/cpu.h"
#include "../ke/printf.h"
#include "../arch/x86_64/paging.h"
#include "../lib/string.h"
#include "../io/pnp.h"
#include "fwcfg.h"

#define PCI_ADDR  0xCF8
#define PCI_DATA  0xCFC

#define PCI_MAX_DEVICES 128             /* a laptop has 30 to 60 */
static PciDevice g_devices[PCI_MAX_DEVICES];
static int       g_count;
static UINT32    g_saved[PCI_MAX_DEVICES][16];   /* configuration headers over S3 */
static const char *g_driver[PCI_MAX_DEVICES];    /* who claimed each function (PciClaim) */
static bool (*g_set_aside[PCI_MAX_DEVICES])(void);   /* how its inbox driver lets go (PciAllowSetAside) */
static PciRange   g_ranges[PCI_MAX_DEVICES][6];  /* each function's BARs as the firmware set them (PciRanges) */
static UINT8      g_nranges[PCI_MAX_DEVICES];

static UINT32 cfg_addr(UINT8 bus, UINT8 dev, UINT8 func, UINT8 off)
{
    return 0x80000000u | ((UINT32)bus << 16) | ((UINT32)(dev & 31) << 11) |
           ((UINT32)(func & 7) << 8) | (off & 0xFC);
}

/* The configuration mechanism is an address port and a data port: one
 * access at a time, from any CPU */
static KSpinLock g_cfg_lock = KSPINLOCK_INIT;

/* A stand-in (self-tests only): one function presents another device's
 * identity (its vendor and device, subsystem and class), so a Windows
 * driver for hardware QEMU does not have (Intel's AX211 Wi-Fi card,
 * step 30.9) installs, loads and probes on a device QEMU has (its edu
 * card).  Only QEMU's host can ask for it, with the firmware configuration
 * file opt/novaos/pci-standin, "VVVV:DDDD VVVV:DDDD SSSS:ssss CCSS": the
 * function to present, the identity it presents (vendor:device), its
 * subsystem (vendor:device) and its class and subclass, in hex.  Reads of
 * those registers return the stand-in's; everything else is the real
 * device's. */
static struct {
    bool   on;
    UINT8  bus, dev, func;
    UINT32 from, id, sub, cls;
} g_standin;

static bool hex_field(const char **pp, int digits, UINT32 *out)
{
    UINT32 v = 0;
    for (int i = 0; i < digits; i++) {
        char c = (*pp)[i];
        int d = c >= '0' && c <= '9' ? c - '0' : (c | 0x20) >= 'a' && (c | 0x20) <= 'f' ? (c | 0x20) - 'a' + 10 : -1;
        if (d < 0) return false;
        v = v << 4 | (UINT32)d;
    }
    *pp += digits;
    *out = v;
    return true;
}

static void standin_read_config(void)
{
    char buf[64];
    int n = FwCfgFile("opt/novaos/pci-standin", buf, sizeof(buf) - 1);
    if (n <= 0) return;
    buf[n] = 0;
    const char *p = buf;
    UINT32 fv, fd, tv, td, sv, sd, cls;
    if (!hex_field(&p, 4, &fv) || *p++ != ':' || !hex_field(&p, 4, &fd) || *p++ != ' ' ||
        !hex_field(&p, 4, &tv) || *p++ != ':' || !hex_field(&p, 4, &td) || *p++ != ' ' ||
        !hex_field(&p, 4, &sv) || *p++ != ':' || !hex_field(&p, 4, &sd) || *p++ != ' ' || !hex_field(&p, 4, &cls)) {
        kprintf("[PCI] opt/novaos/pci-standin: not \"VVVV:DDDD VVVV:DDDD SSSS:ssss CCSS\"\n");
        return;
    }
    g_standin.from = fd << 16 | fv;
    g_standin.id = td << 16 | tv;
    g_standin.sub = sd << 16 | sv;
    g_standin.cls = cls;
}

static UINT32 standin(UINT8 bus, UINT8 dev, UINT8 func, UINT8 off, UINT32 v)
{
    if (!g_standin.on || bus != g_standin.bus || dev != g_standin.dev || func != g_standin.func) return v;
    switch (off & 0xFC) {
    case 0x00: return g_standin.id;
    case 0x08: return g_standin.cls << 16 | (v & 0xFF);          /* (programming interface 0, the real revision) */
    case 0x2C: return g_standin.sub;
    default:   return v;
    }
}

UINT32 PciRead32(UINT8 bus, UINT8 dev, UINT8 func, UINT8 off)
{
    IrqState s = spin_lock_irqsave(&g_cfg_lock);
    outl(PCI_ADDR, cfg_addr(bus, dev, func, off));
    UINT32 v = inl(PCI_DATA);
    spin_unlock_irqrestore(&g_cfg_lock, s);
    return standin(bus, dev, func, off, v);
}

void PciWrite32(UINT8 bus, UINT8 dev, UINT8 func, UINT8 off, UINT32 val)
{
    IrqState s = spin_lock_irqsave(&g_cfg_lock);
    outl(PCI_ADDR, cfg_addr(bus, dev, func, off));
    outl(PCI_DATA, val);
    spin_unlock_irqrestore(&g_cfg_lock, s);
}

UINT16 PciRead16(UINT8 bus, UINT8 dev, UINT8 func, UINT8 off)
{
    return (UINT16)(PciRead32(bus, dev, func, off) >> ((off & 2) * 8));
}

void PciWrite16(UINT8 bus, UINT8 dev, UINT8 func, UINT8 off, UINT16 val)
{
    UINT32 v = PciRead32(bus, dev, func, off);
    int sh = (off & 2) * 8;
    v = (v & ~(0xFFFFu << sh)) | ((UINT32)val << sh);
    PciWrite32(bus, dev, func, off, v);
}

/* The memory and I/O ranges function @i decodes (its BARs, sized with
 * decoding off), for Device Manager's Resources (PciRanges).  At boot,
 * before any driver uses the function. */
static void size_ranges(int i)
{
    const PciDevice *d = &g_devices[i];
    UINT8 type = (UINT8)((PciRead32(d->bus, d->dev, d->func, 0x0C) >> 16) & 0x7F);
    int bars = type == 0 ? 6 : type == 1 ? 2 : 0;
    if (!bars) return;
    UINT16 cmd = PciRead16(d->bus, d->dev, d->func, 0x04);
    PciWrite16(d->bus, d->dev, d->func, 0x04, (UINT16)(cmd & ~3u));
    for (int bar = 0; bar < bars; bar++) {
        UINT8 off = (UINT8)(0x10 + 4 * bar);
        UINT32 lo = PciRead32(d->bus, d->dev, d->func, off);
        bool io = lo & 1, is64 = !io && ((lo >> 1) & 3) == 2 && bar + 1 < bars;
        PciWrite32(d->bus, d->dev, d->func, off, 0xFFFFFFFFu);
        UINT64 mask = PciRead32(d->bus, d->dev, d->func, off) & (io ? ~3ull : ~0xFull);
        PciWrite32(d->bus, d->dev, d->func, off, lo);
        UINT64 base = lo & (io ? ~3u : ~0xFu);
        if (is64) {
            UINT8 off2 = (UINT8)(off + 4);
            UINT32 hi = PciRead32(d->bus, d->dev, d->func, off2);
            PciWrite32(d->bus, d->dev, d->func, off2, 0xFFFFFFFFu);
            mask |= (UINT64)PciRead32(d->bus, d->dev, d->func, off2) << 32;
            PciWrite32(d->bus, d->dev, d->func, off2, hi);
            base |= (UINT64)hi << 32;
        } else {
            mask |= io ? 0xFFFFFFFFFFFF0000ull : 0xFFFFFFFF00000000ull;
        }
        UINT64 size = (mask & 0xFFFFFFFFull) ? ~mask + 1 : 0;
        if (size && base) {
            PciRange *r = &g_ranges[i][g_nranges[i]++];
            r->io = io;
            r->prefetch = !io && (lo & 8);
            r->base = base;
            r->size = size;
        }
        if (is64) bar++;
    }
    PciWrite16(d->bus, d->dev, d->func, 0x04, cmd);
}

int PciRanges(const PciDevice *d, PciRange *out, int max)
{
    for (int i = 0; i < g_count; i++) {
        if (g_devices[i].bus != d->bus || g_devices[i].dev != d->dev || g_devices[i].func != d->func) continue;
        int n = g_nranges[i] < max ? g_nranges[i] : max;
        for (int k = 0; k < n; k++) out[k] = g_ranges[i][k];
        return n;
    }
    return 0;
}

static void probe(UINT8 bus, UINT8 dev, UINT8 func)
{
    UINT32 id = PciRead32(bus, dev, func, 0x00);
    if ((id & 0xFFFF) == 0xFFFF) return;
    if (g_standin.from && !g_standin.on && id == g_standin.from) {
        g_standin.on = true;
        g_standin.bus = bus; g_standin.dev = dev; g_standin.func = func;
        id = PciRead32(bus, dev, func, 0x00);
        kprintf("[PCI] %02x:%02x.%x %04x:%04x stands in for %04x:%04x, subsystem %08x (opt/novaos/pci-standin)\n", bus,
                dev, func, g_standin.from & 0xFFFF, g_standin.from >> 16, id & 0xFFFF, id >> 16,
                g_standin.sub);
    }
    if (g_count >= PCI_MAX_DEVICES) {
        kprintf("[PCI] %02x:%02x.%x %04x:%04x: more than %d functions, not listed\n", bus, dev, func,
                id & 0xFFFF, id >> 16, PCI_MAX_DEVICES);
        return;
    }
    UINT32 cls = PciRead32(bus, dev, func, 0x08);
    PciDevice *d = &g_devices[g_count++];
    d->bus = bus; d->dev = dev; d->func = func;
    d->vendor     = (UINT16)(id & 0xFFFF);
    d->device     = (UINT16)(id >> 16);
    d->class_code = (UINT8)(cls >> 24);
    d->subclass   = (UINT8)(cls >> 16);
    d->prog_if    = (UINT8)(cls >> 8);
    d->irq_line   = (UINT8)PciRead32(bus, dev, func, 0x3C);
    kprintf("[PCI] %02x:%02x.%x %04x:%04x class %02x.%02x\n", bus, dev, func,
            d->vendor, d->device, d->class_code, d->subclass);
    size_ranges(g_count - 1);
}

void PciInitialize(void)
{
    g_count = 0;
    memset(g_driver, 0, sizeof(g_driver));
    standin_read_config();
    for (int bus = 0; bus < 256; bus++) {
        for (int dev = 0; dev < 32; dev++) {
            if ((PciRead32((UINT8)bus, (UINT8)dev, 0, 0) & 0xFFFF) == 0xFFFF) continue;
            probe((UINT8)bus, (UINT8)dev, 0);
            /* multi-function device? (header type bit 7) */
            if (PciRead32((UINT8)bus, (UINT8)dev, 0, 0x0C) & 0x00800000)
                for (int f = 1; f < 8; f++) probe((UINT8)bus, (UINT8)dev, (UINT8)f);
        }
    }
    kprintf("[PCI] %d function(s) found\n", g_count);
}

bool PciFind(UINT16 vendor, const UINT16 *ids, int n, PciDevice *out)
{
    for (int i = 0; i < g_count; i++) {
        if (g_devices[i].vendor != vendor) continue;
        for (int j = 0; j < n; j++) {
            if (g_devices[i].device == ids[j]) {
                if (out) *out = g_devices[i];
                return true;
            }
        }
    }
    return false;
}

bool PciFindNth(UINT16 vendor, const UINT16 *ids, int n, int index, PciDevice *out)
{
    for (int i = 0; i < g_count; i++) {
        if (g_devices[i].vendor != vendor) continue;
        for (int j = 0; j < n; j++) {
            if (g_devices[i].device == ids[j] && index-- == 0) {
                if (out) *out = g_devices[i];
                return true;
            }
        }
    }
    return false;
}

UINT64 PciBarAddress(const PciDevice *d, int bar)
{
    UINT8 off = (UINT8)(0x10 + bar * 4);
    UINT32 lo = PciRead32(d->bus, d->dev, d->func, off);
    if (lo & 1) return 0;                          /* I/O BAR */
    UINT64 addr = lo & ~0xFu;
    if (((lo >> 1) & 3) == 2)                      /* 64-bit BAR */
        addr |= (UINT64)PciRead32(d->bus, d->dev, d->func, (UINT8)(off + 4)) << 32;
    return addr;
}

/* Size of a memory BAR: write all ones, see which address bits stick */
static UINT64 bar_size(const PciDevice *d, int bar)
{
    UINT8 off = (UINT8)(0x10 + bar * 4);
    bool is64 = ((PciRead32(d->bus, d->dev, d->func, off) >> 1) & 3) == 2;
    UINT16 cmd = PciRead16(d->bus, d->dev, d->func, 0x04);
    PciWrite16(d->bus, d->dev, d->func, 0x04, (UINT16)(cmd & ~2u));   /* decoding off meanwhile */
    UINT32 lo = PciRead32(d->bus, d->dev, d->func, off), hi = 0;
    PciWrite32(d->bus, d->dev, d->func, off, 0xFFFFFFFFu);
    UINT64 mask = PciRead32(d->bus, d->dev, d->func, off) & ~0xFull;
    PciWrite32(d->bus, d->dev, d->func, off, lo);
    if (is64) {
        hi = PciRead32(d->bus, d->dev, d->func, (UINT8)(off + 4));
        PciWrite32(d->bus, d->dev, d->func, (UINT8)(off + 4), 0xFFFFFFFFu);
        mask |= (UINT64)PciRead32(d->bus, d->dev, d->func, (UINT8)(off + 4)) << 32;
        PciWrite32(d->bus, d->dev, d->func, (UINT8)(off + 4), hi);
    } else {
        mask |= 0xFFFFFFFF00000000ull;
    }
    PciWrite16(d->bus, d->dev, d->func, 0x04, cmd);
    return mask ? ~mask + 1 : 0;
}

#define PHYSMAP_SIZE (64ull << 30)
/* MMIO window: after the physmap, in the same top-level page table entry,
 * which every address space shares (paging_create_process_pt).  The base
 * must clear the physmap's real span, not just its nominal 64 GiB: the
 * bootloader extends the physmap to the framebuffer's end (on the user's
 * Acer the framebuffer sits at 256 GiB, so the physmap's huge pages cover
 * the first GiB above 256 GiB and a window starting there can never be
 * mapped into — every high BAR failed that way).  +320 GiB leaves the
 * window 64 GiB before the mapped-allocation base at +384 GiB (vmm.c). */
static UINT64 g_mmio_next = PHYSMAP_BASE + (320ull << 30);
static KSpinLock g_mmio_lock = KSPINLOCK_INIT;

volatile void *PciMapBar(const PciDevice *d, int bar)
{
    UINT64 pa = PciBarAddress(d, bar);
    if (!pa) return NULL;
    UINT64 size = bar_size(d, bar);
    volatile void *va = PciMapPhysical(pa, size);
    if (!va) kprintf("[PCI] cannot map BAR%d at %llx\n", bar, (unsigned long long)pa);
    return va;
}

volatile void *PciMapPhysical(UINT64 pa, UINT64 size)
{
    if (size < PAGE_SIZE) size = PAGE_SIZE;
    if (pa + size <= PHYSMAP_SIZE) return (volatile void *)(uintptr_t)(PHYSMAP_BASE + pa);
    UINT64 off = pa & (PAGE_SIZE - 1);
    pa -= off;
    size = (size + off + PAGE_SIZE - 1) & ~(UINT64)(PAGE_SIZE - 1);
    IrqState s = spin_lock_irqsave(&g_mmio_lock);
    UINT64 va = g_mmio_next;
    g_mmio_next += size;
    spin_unlock_irqrestore(&g_mmio_lock, s);
    if (!NT_SUCCESS(paging_map((uintptr_t)va, (uintptr_t)pa, (size_t)size,
                               MAP_WRITABLE | MAP_NO_CACHE | MAP_NO_EXEC))) {
        kprintf("[PCI] paging_map of %llx at VA %llx (%llu bytes) failed\n",
                (unsigned long long)pa, (unsigned long long)va,
                (unsigned long long)size);
        return NULL;
    }
    return (volatile void *)(uintptr_t)(va + off);
}

void PciEnableDevice(const PciDevice *d)
{
    UINT16 cmd = PciRead16(d->bus, d->dev, d->func, 0x04);
    cmd |= (1u << 1) | (1u << 2);                  /* memory space, bus master */
    cmd |= (1u << 10);          /* INTx off: drivers poll (no IOAPIC routing yet) */
    PciWrite16(d->bus, d->dev, d->func, 0x04, cmd);
}

bool PciFindClass(UINT8 class_code, UINT8 subclass, UINT8 prog_if, int index, PciDevice *out)
{
    for (int i = 0; i < g_count; i++) {
        const PciDevice *d = &g_devices[i];
        if (d->class_code == class_code && d->subclass == subclass && d->prog_if == prog_if && index-- == 0) {
            *out = *d;
            return true;
        }
    }
    return false;
}

/* S3 takes the devices' power: their configuration (BARs, command
 * register, bridge bus numbers) goes back as it was, in scan order so a
 * bridge is set before the devices behind it, the command register last */
void PciSaveAll(void)
{
    for (int i = 0; i < g_count; i++)
        for (int r = 0; r < 16; r++)
            g_saved[i][r] = PciRead32(g_devices[i].bus, g_devices[i].dev, g_devices[i].func, (UINT8)(r * 4));
}

/* (by the waking CPU alone, before the others run: without the lock,
 * which a CPU stopped for the sleep may have been holding) */
void PciRestoreAll(void)
{
    for (int i = 0; i < g_count; i++) {
        const PciDevice *d = &g_devices[i];
        for (int r = 15; r >= 1; r--) {
            /* the command register last; the status half is write-1-to-clear */
            UINT32 v = r == 1 ? g_saved[i][1] & 0xFFFFu : g_saved[i][r];
            outl(PCI_ADDR, cfg_addr(d->bus, d->dev, d->func, (UINT8)(r * 4)));
            outl(PCI_DATA, v);
        }
    }
}

void PciClaim(const PciDevice *d, const char *driver)
{
    for (int i = 0; i < g_count; i++)
        if (g_devices[i].bus == d->bus && g_devices[i].dev == d->dev && g_devices[i].func == d->func) {
            g_driver[i] = driver;
            PnpSetDriver(PnpPciNode(d->bus, d->dev, d->func), driver);   /* (its device node: started) */
            return;
        }
}

static int index_of(const PciDevice *d)
{
    for (int i = 0; i < g_count; i++)
        if (g_devices[i].bus == d->bus && g_devices[i].dev == d->dev && g_devices[i].func == d->func) return i;
    return -1;
}

void PciAllowSetAside(const PciDevice *d, bool (*set_aside)(void))
{
    int i = index_of(d);
    if (i < 0) return;
    g_set_aside[i] = set_aside;
    PnpSetInbox(PnpPciNode(d->bus, d->dev, d->func), set_aside != NULL);
}

bool PciSetAside(const PciDevice *d)
{
    int i = index_of(d);
    if (i < 0 || !g_set_aside[i]) return false;
    kprintf("[PCI] %02x:%02x.%x: %s steps aside for an installed Windows driver\n", d->bus, d->dev, d->func,
            g_driver[i] ? g_driver[i] : "its driver");
    if (!g_set_aside[i]()) return false;
    UINT32 node = PnpPciNode(d->bus, d->dev, d->func);
    g_set_aside[i] = NULL;
    g_driver[i] = NULL;
    PnpSetInbox(node, false);
    PnpSetProblem(node, 28);                                  /* (no driver, until the PnP manager starts one) */
    return true;
}

bool PciAt(int index, PciDevice *out, const char **driver)
{
    if (index < 0 || index >= g_count) return false;
    if (out) *out = g_devices[index];
    if (driver) *driver = g_driver[index];
    return true;
}

const char *PciClassName(const PciDevice *d)
{
    UINT8 c = d->class_code, s = d->subclass, p = d->prog_if;
    switch (c) {
    case 0x01:
        if (s == 0x01) return "IDE";
        if (s == 0x06) return p == 0x01 ? "SATA (AHCI)" : "SATA";
        if (s == 0x08) return p == 0x02 ? "NVMe" : "Non-volatile memory";
        return "Storage";
    case 0x02: return s == 0x80 ? "Network (other)" : s == 0x00 ? "Ethernet" : "Network";
    case 0x03: return s == 0x00 ? "VGA display" : "Display";
    case 0x04:
        if (s == 0x03) return "HD Audio";
        if (s == 0x01) return "Audio (DSP)";
        return "Multimedia";
    case 0x05: return "Memory";
    case 0x06:
        if (s == 0x00) return "Host bridge";
        if (s == 0x01) return "ISA bridge";
        if (s == 0x04) return "PCI bridge";
        return "Bridge";
    case 0x07: return s == 0x00 ? "Serial port" : s == 0x80 ? "Communication" : "Serial";
    case 0x08: return s == 0x80 ? "System peripheral" : "System";
    case 0x09: return "Input";
    case 0x0C:
        if (s == 0x03) return p == 0x30 ? "USB (xHCI)" : p == 0x20 ? "USB (EHCI)" : p == 0x10 ? "USB (OHCI)" :
                              p == 0x00 ? "USB (UHCI)" : p == 0x40 ? "USB4" : "USB";
        if (s == 0x05) return "SMBus";
        if (s == 0x80) return "Serial bus (other)";
        return "Serial bus";
    case 0x0D: return "Wireless";
    case 0x10: return "Encryption";
    case 0x11: return "Signal processing";
    case 0x12: return "Accelerator";
    case 0x13: return "Instrumentation";
    default:   return "Other";
    }
}
