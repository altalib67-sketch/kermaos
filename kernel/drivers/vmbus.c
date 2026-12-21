/*
 * vmbus.c — Hyper-V's VMBus: hypercalls, the SynIC, channel offers and rings
 *
 * The steps (Hyper-V's Top Level Functional Specification for the
 * hypervisor part; the VMBus messages and their layouts are the ones
 * Linux's hv_vmbus and FreeBSD's vmbus drivers use):
 *
 *   1. CPUID 0x40000000 says "Microsoft Hv"; 0x40000003 lists the SynIC,
 *      the hypercall MSRs and the PostMessage / SignalEvent hypercalls.
 *   2. A guest OS ID, then the hypercall page: the hypervisor fills a page
 *      the guest names with the code that makes a hypercall (vmcall or
 *      vmmcall).  It lives in the physmap, which is executable.
 *   3. The SynIC on CPU 0: the message page (one 256-byte slot per
 *      synthetic interrupt source, SINT), the event flags page, SINT 2 (the
 *      one VMBus uses) unmasked on its own vector.
 *   4. INITIATE_CONTACT with the newest VMBus version first, until the host
 *      takes one; then REQUESTOFFERS: one OFFERCHANNEL message per device,
 *      then ALLOFFERS_DELIVERED.
 *   5. For each device a NovaOS driver takes: its rings (one block of
 *      pages, outbound then inbound) described to the host as a GPADL,
 *      then OPENCHANNEL.  The host answers each with a message.
 *
 * Everything that waits for a message runs once, in VmbusInit on CPU 0
 * before interrupts are on, polling the message slot (the SynIC is per
 * CPU).  After that the channels need no messages: VmbusPoll reads their
 * inbound rings from the device poll thread (the inbound rings say "no
 * signal": interrupt_mask), and VmbusSend writes the outbound one and
 * signals the host with the SignalEvent hypercall, which any CPU may make.
 * A driver that waits for its answer (storvsc.c's disk reads) reads its
 * own channel with VmbusPollChannel meanwhile; a flag keeps one reader per
 * channel at a time.  VmbusInit runs before the disks are looked at
 * (PersistInit), so Hyper-V's SCSI disks can hold drive C:.
 */

#include "vmbus.h"
#include "vmbus_ring.h"
#include "hv_input.h"
#include "hv_util.h"
#include "storvsc.h"
#include "hv_video.h"
#include "netvsc.h"
#include "../hal/ioapic.h"
#include "../arch/x86_64/idt.h"
#include "../arch/x86_64/apic.h"
#include "../arch/x86_64/cpu.h"
#include "../mm/vmm.h"
#include "../lib/string.h"
#include "../ke/printf.h"
#include "../ke/scheduler.h"
#include "../ke/smp.h"

#define HV_MSR_GUEST_OS_ID   0x40000000
#define HV_MSR_HYPERCALL     0x40000001
#define HV_MSR_VP_INDEX      0x40000002
#define HV_MSR_TIME_REF_COUNT 0x40000020
#define HV_MSR_SCONTROL      0x40000080
#define HV_MSR_SIEFP         0x40000082
#define HV_MSR_SIMP          0x40000083
#define HV_MSR_EOM           0x40000084
#define HV_MSR_SINT0         0x40000090

#define HV_FEAT_REF_COUNT    (1u << 1)    /* CPUID 0x40000003 EAX */
#define HV_FEAT_SYNIC        (1u << 2)
#define HV_FEAT_HYPERCALL    (1u << 5)
#define HV_FEAT_VP_INDEX     (1u << 6)
#define HV_PRIV_POST_MESSAGE (1u << 4)    /* ... EBX */
#define HV_PRIV_SIGNAL_EVENT (1u << 5)

#define HVCALL_POST_MESSAGE  0x005C
#define HVCALL_SIGNAL_EVENT  0x005D
#define HV_HYPERCALL_FAST    (1ull << 16)
#define HV_STATUS_INSUFFICIENT_BUFFERS 0x13

/* An open-source OS (bit 63), NovaOS's own OS type, version 1 */
#define NOVAOS_GUEST_ID      ((1ull << 63) | (0x7Full << 56) | (1ull << 16))

#define VMBUS_SINT           2
#define VMBUS_CONN_MESSAGE   1            /* where messages go before VMBus 5.0 */
#define VMBUS_CONN_MESSAGE_5 4            /* ... from 5.0 (the host may name another) */

/* VMBus channel messages */
#define CHMSG_OFFERCHANNEL       1
#define CHMSG_RESCIND_OFFER      2
#define CHMSG_REQUESTOFFERS      3
#define CHMSG_ALLOFFERS_DELIVERED 4
#define CHMSG_OPENCHANNEL        5
#define CHMSG_OPENCHANNEL_RESULT 6
#define CHMSG_CLOSECHANNEL       7
#define CHMSG_GPADL_HEADER       8
#define CHMSG_GPADL_BODY         9
#define CHMSG_GPADL_CREATED      10
#define CHMSG_GPADL_TEARDOWN     11
#define CHMSG_GPADL_TORNDOWN     12
#define CHMSG_INITIATE_CONTACT   14
#define CHMSG_VERSION_RESPONSE   15
#define CHMSG_UNLOAD             16
#define CHMSG_UNLOAD_RESPONSE    17
#define CHMSG_RELID_RELEASED     21

/* The reserved bits of the SynIC MSRs, which a write keeps as they are
 * (the specification's rule, as Linux and FreeBSD do) */
#define HV_SIMP_RSVD         0xFFEull     /* SIMP, SIEFP: bit 0 enable, bits 12-63 the page */
#define HV_SINT_RSVD         (~0x300FFull) /* vector, masked (16), auto-EOI (17) */
#define HV_SCONTROL_RSVD     (~1ull)

/* How long the host gets to answer one message.  It answers in
 * microseconds, but the delay loop counts the TSC, whose rate came from a
 * calibration that may be off under a hypervisor: generous, so a slow
 * clock never cuts the handshake short */
#define REPLY_MS             5000

#define RING_PAGES   10                   /* each way, as Linux's input drivers */
#define MAX_OFFERS   32
#define MAX_CHANNELS 16
#define PKT_MAX      4096                 /* (a shutdown request is 2088 bytes) */

/* A message slot of the SynIC message page */
typedef struct {
    volatile UINT32 type;                 /* 0: empty */
    UINT8           size;
    volatile UINT8  flags;                /* bit 0: another one waits (write EOM) */
    UINT8           reserved[2];
    UINT64          sender;
    UINT8           payload[240];
} HvMessage;

typedef struct __attribute__((packed)) {
    UINT32 msgtype, padding;
} ChHeader;

typedef struct __attribute__((packed)) {
    ChHeader h;
    UINT32   version;
    UINT32   target_vcpu;
    union {
        UINT64 interrupt_page;            /* before 5.0 */
        struct { UINT8 msg_sint, msg_vtl, reserved[2]; UINT32 features; };
    };
    UINT64   monitor_page1, monitor_page2;
} ChInitiateContact;

typedef struct __attribute__((packed)) {
    ChHeader h;
    UINT8    supported, state;
    UINT16   padding;
    UINT32   msg_conn_id;
} ChVersionResponse;

typedef struct __attribute__((packed)) {
    ChHeader h;
    UINT8    if_type[16], if_instance[16];
    UINT64   reserved1, reserved2;
    UINT16   chn_flags, mmio_megabytes;
    UINT8    user_defined[120];
    UINT16   sub_channel_index, reserved3;
    UINT32   child_relid;
    UINT8    monitorid, monitor_allocated;
    UINT16   is_dedicated_interrupt;
    UINT32   connection_id;
} ChOffer;

#define GPADL_HEADER_PFNS 26               /* what fits in one message; the rest in GPADL_BODY ones */
#define GPADL_BODY_PFNS   28

typedef struct __attribute__((packed)) {
    ChHeader h;
    UINT32   child_relid, gpadl;
    UINT16   range_buflen, rangecount;
    UINT32   byte_count, byte_offset;
    UINT64   pfn[GPADL_HEADER_PFNS];
} ChGpadlHeader;

typedef struct __attribute__((packed)) {
    ChHeader h;
    UINT32   msgnum, gpadl;
    UINT64   pfn[GPADL_BODY_PFNS];
} ChGpadlBody;

typedef struct __attribute__((packed)) {
    ChHeader h;
    UINT32   child_relid, gpadl, status;
} ChGpadlCreated;

typedef struct __attribute__((packed)) {
    ChHeader h;
    UINT32   child_relid, openid, gpadl, target_vp, downstream_offset;
    UINT8    user_data[120];
} ChOpenChannel;

typedef struct __attribute__((packed)) {
    ChHeader h;
    UINT32   child_relid, openid, status;
} ChOpenResult;

_Static_assert(sizeof(ChInitiateContact) == 40, "INITIATE_CONTACT");
_Static_assert(sizeof(ChOffer) == 196, "OFFERCHANNEL");
_Static_assert(sizeof(ChGpadlHeader) == 28 + 8 * GPADL_HEADER_PFNS && sizeof(ChGpadlHeader) <= 240, "GPADL_HEADER");
_Static_assert(sizeof(ChGpadlBody) == 240, "GPADL_BODY");
_Static_assert(sizeof(ChOpenChannel) == 148, "OPENCHANNEL");

struct VmbusChannel {
    const VmbusDriver *drv;
    void   *ctx;
    VmRing  out, in;
    UINT32  relid, conn_id;
    bool    dedicated;
    UINT16  mmio_mb;
    UINT8  *pkt, *head;                  /* PKT_MAX each */
    volatile int reading;                 /* someone reads the inbound ring */
    volatile bool gone;                   /* the host took the device away */
    UINT32  gpadl[4];                     /* what to tear down then: the rings, the driver's buffers */
    int     ngpadl;
};

typedef struct {
    UINT8  type[16];
    UINT32 relid, conn_id;
    bool   dedicated;
    UINT16 mmio_mb;
} Offer;

static const VmbusDriver *const g_drivers[] = {
    &HvKeyboardDriver, &HvMouseDriver, &HvShutdownDriver, &HvTimeSyncDriver, &HvHeartbeatDriver,
    &HvKvpDriver, &HvStorageDriver, &HvVideoDriver, &HvNetworkDriver,
};

static void         *g_hypercall_page;
static HvMessage    *g_simp;
static UINT8        *g_post;              /* the PostMessage input */
static UINT8        *g_int_page;          /* before 5.0: the interrupt bits (send half second) */
static UINT32        g_msg_conn;
static UINT32        g_vp;
static bool          g_ref_count;         /* HV_MSR_TIME_REF_COUNT reads */
static Offer         g_offers[MAX_OFFERS];
static int           g_noffers;
static VmbusChannel *g_ch[MAX_CHANNELS];
static int           g_nch;
static volatile bool g_ready;
static UINT8        *g_siefp;             /* the event flags: which channel signalled */
static Thread       *g_thread;            /* "vmbus": reads the channels and the host's messages */
static volatile UINT32 g_kick;
static UINT8         g_kept[4][240];      /* offers and rescinds that came while an answer was awaited */
static int           g_nkept;

static inline UINT64 phys(const void *va) { return (UINT64)(uintptr_t)va - PHYSMAP_BASE; }

static UINT64 hv_call(UINT64 control, UINT64 in, UINT64 out)
{
    UINT64 status;
    register UINT64 r8 __asm__("r8") = out;
    __asm__ volatile ("call *%[pg]"
                      : "=a"(status), "+c"(control), "+d"(in), "+r"(r8)
                      : [pg] "m"(g_hypercall_page)
                      : "cc", "memory", "r9", "r10", "r11");
    return status & 0xFFFF;
}

static UINT64 post_message(const void *msg, UINT32 len)
{
    UINT64 st = 0;
    for (int tries = 0; tries < 20; tries++) {
        UINT32 *p = (UINT32 *)g_post;
        p[0] = g_msg_conn;
        p[1] = 0;
        p[2] = 1;                         /* a VMBus channel message */
        p[3] = len;
        memcpy(g_post + 16, msg, len);
        st = hv_call(HVCALL_POST_MESSAGE, phys(g_post), 0);
        if (st != HV_STATUS_INSUFFICIENT_BUFFERS) break;
        udelay(1000);
    }
    return st;
}

/* The VMBus message waiting in the slot: its type, payload in @out (240
 * bytes); 0 when none */
static UINT32 take_message(UINT8 *out)
{
    HvMessage *slot = &g_simp[VMBUS_SINT];
    if (!slot->type) return 0;
    memcpy(out, slot->payload, sizeof(slot->payload));
    slot->type = 0;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (slot->flags & 1) wrmsr(HV_MSR_EOM, 0);    /* deliver the next one */
    return ((ChHeader *)out)->msgtype;
}

/* The next VMBus message within @ms milliseconds; 0 when none came */
static UINT32 wait_message(UINT8 *out, UINT32 ms)
{
    for (UINT32 t = 0; t <= ms * 10; t++) {
        UINT32 got = take_message(out);
        if (got) return got;
        udelay(100);
    }
    return 0;
}

/* The answer of @type whose 32-bit field at @at is @value, within @ms
 * milliseconds of each message; an offer or a rescind that comes
 * meanwhile is kept for the vmbus thread.  False when none came */
static bool wait_reply(UINT8 *msg, UINT32 type, UINT32 at, UINT32 value, UINT32 ms)
{
    for (;;) {
        UINT32 got = wait_message(msg, ms);
        if (!got) return false;
        if (got == type && *(const UINT32 *)(msg + at) == value) return true;
        if ((got == CHMSG_OFFERCHANNEL || got == CHMSG_RESCIND_OFFER) && g_nkept < 4)
            memcpy(g_kept[g_nkept++], msg, 240);
    }
}

static void guid_text(const UINT8 *g, char *s, size_t cap)
{
    ksnprintf(s, cap, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
              g[3], g[2], g[1], g[0], g[5], g[4], g[7], g[6],
              g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
}

/* Devices worth a name in the log (NovaOS drives the keyboard, the mouse,
 * shutdown, time sync, heartbeat, key-value exchange, SCSI storage, video and
 * network) */
static const struct { const char *guid, *name; } g_known[] = {
    { "f912ad6d-2b17-48ea-bd65-f927a61c7684", "keyboard" },
    { "cfa8b69e-5b4a-4cc0-b98b-8ba1a1f3f95a", "mouse" },
    { "da0a7802-e377-4aac-8e77-0558eb1073f8", "video" },
    { "ba6163d9-04a1-4d29-b605-72e2ffb1dc7f", "SCSI storage" },
    { "32412632-86cb-44a2-9b5c-50d1417354f5", "IDE storage (no driver: a Generation 1 VM's)" },
    { "f8615163-df3e-46c5-913f-f2d2f965ed0e", "network" },
    { "0e0b6031-5213-4934-818b-38d90ced39db", "shutdown" },
    { "9527e630-d0ae-497b-adce-e80ab0175caf", "time sync" },
    { "57164f39-9115-4e78-ab55-382f3bd5422d", "heartbeat" },
    { "a9a0f4e7-5a45-4d96-b827-8a841e8c03e6", "key-value exchange" },
    { "525074dc-8985-46e2-8057-a307dc18a502", "dynamic memory (no driver)" },
};

/* Log the host's offer and keep it (in *@out too); false when there is no
 * room for it */
static bool take_offer(const ChOffer *o, Offer *out)
{
    char g[40];
    guid_text(o->if_type, g, sizeof(g));
    const char *name = "unknown";
    for (UINT32 k = 0; k < sizeof(g_known) / sizeof(g_known[0]); k++)
        if (!strcmp(g, g_known[k].guid)) name = g_known[k].name;
    kprintf("[VMBUS] Device %u: %s {%s}%s\n", o->child_relid, name, g,
            __atomic_load_n(&g_ready, __ATOMIC_ACQUIRE) ? " (added)" : "");
    Offer s;
    memcpy(s.type, o->if_type, 16);
    s.relid = o->child_relid;
    s.conn_id = o->connection_id;
    s.dedicated = o->is_dedicated_interrupt & 1;
    s.mmio_mb = o->mmio_megabytes;
    if (out) *out = s;
    if (g_noffers >= MAX_OFFERS) return out != NULL;
    g_offers[g_noffers++] = s;
    return true;
}

static bool connect(void)
{
    static const UINT32 versions[] = { 0x50003, 0x50002, 0x50001, 0x50000, 0x40001, 0x40000, 0x30000 };
    UINT8 msg[240];
    for (UINT32 i = 0; i < sizeof(versions) / sizeof(versions[0]); i++) {
        UINT32 v = versions[i];
        ChInitiateContact c;
        memset(&c, 0, sizeof(c));
        c.h.msgtype = CHMSG_INITIATE_CONTACT;
        c.version = v;
        c.target_vcpu = g_vp;
        if (v >= 0x50000) { c.msg_sint = VMBUS_SINT; g_msg_conn = VMBUS_CONN_MESSAGE_5; }
        else              { c.interrupt_page = phys(g_int_page); g_msg_conn = VMBUS_CONN_MESSAGE; }
        UINT8 *mon = kernel_alloc_pages(2);
        if (!mon) return false;
        memset(mon, 0, 2 * VMBUS_PAGE);
        c.monitor_page1 = phys(mon);
        c.monitor_page2 = phys(mon) + VMBUS_PAGE;
        UINT64 st = post_message(&c, sizeof(c));
        UINT32 got = st ? 0 : wait_message(msg, REPLY_MS);
        while (got && got != CHMSG_VERSION_RESPONSE) got = wait_message(msg, REPLY_MS);
        ChVersionResponse *r = (ChVersionResponse *)msg;
        if (got && r->supported) {
            if (v >= 0x50000 && r->msg_conn_id) g_msg_conn = r->msg_conn_id;
            kprintf("[VMBUS] Connected: VMBus %u.%u (CPU 0 is virtual processor %u)\n", v >> 16, v & 0xFFFF, g_vp);
            return true;
        }
        kernel_free_pages(mon, 2);
        kprintf("[VMBUS] VMBus %u.%u: %s\n", v >> 16, v & 0xFFFF,
                st ? "cannot post the message" : got ? "not taken" : "no answer");
        if (!st && !got) return false;    /* (the host answers even a version it refuses) */
        if (st && v < 0x50000) {          /* (an older host has no connection 4: tried on) */
            kprintf("[VMBUS] Cannot post messages (hypercall status 0x%lx)\n", st);
            return false;
        }
    }
    kprintf("[VMBUS] The host took no VMBus version Kandaka speaks\n");
    return false;
}

/* Give the host @pages pages from @pa (contiguous) on channel @relid: the
 * GPADL's number, 0 when the host did not take them */
static UINT32 gpadl_create(UINT32 relid, UINT64 pa, UINT32 pages, const char *who)
{
    static UINT32 next_gpadl = 0xE1E10;
    UINT8 msg[240];
    ChGpadlHeader g;
    memset(&g, 0, sizeof(g));
    g.h.msgtype = CHMSG_GPADL_HEADER;
    g.child_relid = relid;
    g.gpadl = next_gpadl++;
    g.range_buflen = (UINT16)(8 + 8 * pages);
    g.rangecount = 1;
    g.byte_count = pages * VMBUS_PAGE;
    UINT32 n = pages < GPADL_HEADER_PFNS ? pages : GPADL_HEADER_PFNS;
    for (UINT32 i = 0; i < n; i++) g.pfn[i] = (pa >> 12) + i;
    UINT64 st = post_message(&g, 28 + 8 * n);
    for (UINT32 done = n, num = 1; !st && done < pages; num++) {     /* the rest of the page list */
        ChGpadlBody b;
        memset(&b, 0, sizeof(b));
        b.h.msgtype = CHMSG_GPADL_BODY;
        b.msgnum = num;
        b.gpadl = g.gpadl;
        UINT32 k = pages - done < GPADL_BODY_PFNS ? pages - done : GPADL_BODY_PFNS;
        for (UINT32 i = 0; i < k; i++) b.pfn[i] = (pa >> 12) + done + i;
        st = post_message(&b, 16 + 8 * k);
        done += k;
    }
    bool got = !st && wait_reply(msg, CHMSG_GPADL_CREATED, 12, g.gpadl, REPLY_MS);
    if (!got || ((ChGpadlCreated *)msg)->status) {
        kprintf("[VMBUS] %s: the host did not take %u pages (status 0x%lx/%u)\n", who, pages,
                st, got ? ((ChGpadlCreated *)msg)->status : 0);
        return 0;
    }
    return g.gpadl;
}

static bool open_channel(const Offer *o, const VmbusDriver *drv)
{
    UINT8 msg[240];
    VmbusChannel *ch = kzalloc(sizeof(VmbusChannel));
    UINT8 *rings = kernel_alloc_pages(2 * RING_PAGES);
    if (ch) ch->pkt = kzalloc(PKT_MAX);
    if (ch) ch->head = kzalloc(PKT_MAX);
    if (!ch || !rings || !ch->pkt || !ch->head) { kprintf("[VMBUS] %s: out of memory\n", drv->name); return false; }
    vm_ring_init(&ch->out, rings, RING_PAGES);
    vm_ring_init(&ch->in, rings + RING_PAGES * VMBUS_PAGE, RING_PAGES);
    ch->drv = drv;
    ch->relid = o->relid;
    ch->conn_id = o->conn_id;
    ch->dedicated = o->dedicated;
    ch->mmio_mb = o->mmio_mb;

    UINT32 gpadl = gpadl_create(o->relid, phys(rings), 2 * RING_PAGES, drv->name);
    if (!gpadl) return false;
    ch->gpadl[ch->ngpadl++] = gpadl;

    ChOpenChannel op;
    memset(&op, 0, sizeof(op));
    op.h.msgtype = CHMSG_OPENCHANNEL;
    op.child_relid = o->relid;
    op.openid = o->relid;
    op.gpadl = gpadl;
    op.target_vp = g_vp;
    op.downstream_offset = RING_PAGES;
    UINT64 st = post_message(&op, sizeof(op));
    bool got = !st && wait_reply(msg, CHMSG_OPENCHANNEL_RESULT, 12, op.openid, REPLY_MS);
    if (!got || ((ChOpenResult *)msg)->status) {
        kprintf("[VMBUS] %s: the host did not open it (status 0x%lx/%u)\n", drv->name,
                st, got ? ((ChOpenResult *)msg)->status : 0);
        return false;
    }
    ch->in.hdr->interrupt_mask = 0;       /* the host signals: SINT2, the event flags */
    g_ch[g_nch++] = ch;
    kprintf("[VMBUS] %s: channel %u open\n", drv->name, o->relid);
    ch->ctx = drv->opened(ch);
    if (drv->started && ch->ctx) drv->started(ch->ctx);
    return true;
}

/* SINT2: a message in the slot, or a channel signalled (its relid's bit
 * in the event flags).  The flags are cleared (the host interrupts again
 * only for a bit that was clear) and the vmbus thread reads everything */
static void vmbus_irq(void *ctx)
{
    (void)ctx;
    volatile UINT32 *flags = (volatile UINT32 *)(g_siefp + VMBUS_SINT * 256);
    for (int i = 0; i < 64; i++)
        if (flags[i]) __atomic_exchange_n(&flags[i], 0, __ATOMIC_ACQ_REL);
    __atomic_store_n(&g_kick, 1, __ATOMIC_RELEASE);
    if (g_thread) sched_unblock(g_thread);
}

/* Drop a connection someone before NovaOS made (the firmware, or a NovaOS
 * that restarted without a reset), so INITIATE_CONTACT starts afresh */
static void unload(void)
{
    UINT8 msg[240];
    ChHeader u = { CHMSG_UNLOAD, 0 };
    g_msg_conn = VMBUS_CONN_MESSAGE;
    if (post_message(&u, sizeof(u))) { g_msg_conn = VMBUS_CONN_MESSAGE_5; post_message(&u, sizeof(u)); }
    UINT32 got;
    while ((got = wait_message(msg, REPLY_MS)) && got != CHMSG_UNLOAD_RESPONSE) {}
    kprintf("[VMBUS] Unload: %s\n", got ? "done" : "no answer");
}

bool VmbusInit(void)
{
    if (!(cpuid(1, 0).ecx & (1u << 31))) return false;            /* no hypervisor */
    CpuidResult id = cpuid(0x40000000, 0);
    if (id.ebx != 0x7263694D || id.ecx != 0x666F736F || id.edx != 0x76482074 || id.eax < 0x40000003)
        return false;                                              /* not "Microsoft Hv" */
    CpuidResult f = cpuid(0x40000003, 0);
    if (!(f.eax & HV_FEAT_SYNIC) || !(f.eax & HV_FEAT_HYPERCALL) ||
        !(f.ebx & HV_PRIV_POST_MESSAGE) || !(f.ebx & HV_PRIV_SIGNAL_EVENT)) {
        kprintf("[VMBUS] Hyper-V without the SynIC or its hypercalls (features 0x%x, privileges 0x%x): no VMBus\n",
                f.eax, f.ebx);
        return false;
    }
    kprintf("[VMBUS] Hyper-V found (features 0x%x, privileges 0x%x)\n", f.eax, f.ebx);

    g_hypercall_page = kernel_alloc_pages(1);
    g_simp = kernel_alloc_pages(1);
    UINT8 *siefp = g_siefp = kernel_alloc_pages(1);
    g_post = kernel_alloc_pages(1);
    g_int_page = kernel_alloc_pages(1);
    if (!g_hypercall_page || !g_simp || !siefp || !g_post || !g_int_page) return false;
    memset(g_simp, 0, VMBUS_PAGE);
    memset(siefp, 0, VMBUS_PAGE);
    memset(g_int_page, 0, VMBUS_PAGE);

    wrmsr(HV_MSR_GUEST_OS_ID, NOVAOS_GUEST_ID);
    wrmsr(HV_MSR_HYPERCALL, phys(g_hypercall_page) | 1);
    if (!(rdmsr(HV_MSR_HYPERCALL) & 1)) {
        kprintf("[VMBUS] The hypervisor did not enable hypercalls\n");
        return false;
    }
    g_vp = (f.eax & HV_FEAT_VP_INDEX) ? (UINT32)rdmsr(HV_MSR_VP_INDEX) : 0;
    g_ref_count = f.eax & HV_FEAT_REF_COUNT;

    IrqInstall(IRQ_VMBUS, vmbus_irq, NULL);
    wrmsr(HV_MSR_SIMP, (rdmsr(HV_MSR_SIMP) & HV_SIMP_RSVD) | phys(g_simp) | 1);
    wrmsr(HV_MSR_SIEFP, (rdmsr(HV_MSR_SIEFP) & HV_SIMP_RSVD) | phys(siefp) | 1);
    wrmsr(HV_MSR_SINT0 + VMBUS_SINT, (rdmsr(HV_MSR_SINT0 + VMBUS_SINT) & HV_SINT_RSVD) | IRQ_VMBUS);
    wrmsr(HV_MSR_SCONTROL, (rdmsr(HV_MSR_SCONTROL) & HV_SCONTROL_RSVD) | 1);

    if (!connect()) {                     /* (a connection left over: drop it, then once more) */
        unload();
        if (!connect()) return false;
    }

    UINT8 msg[240];
    ChHeader req = { CHMSG_REQUESTOFFERS, 0 };
    if (post_message(&req, sizeof(req))) { kprintf("[VMBUS] Cannot ask for the devices\n"); return false; }
    for (;;) {
        UINT32 got = wait_message(msg, 2000);
        if (!got || got == CHMSG_ALLOFFERS_DELIVERED) {
            kprintf("[VMBUS] %d devices offered%s\n", g_noffers, got ? "" : " (the list never ended)");
            break;
        }
        if (got == CHMSG_OFFERCHANNEL) take_offer((ChOffer *)msg, NULL);
    }

    for (int i = 0; i < g_noffers; i++)
        for (UINT32 d = 0; d < sizeof(g_drivers) / sizeof(g_drivers[0]); d++)
            if (!memcmp(g_offers[i].type, g_drivers[d]->type, 16) && g_nch < MAX_CHANNELS)
                open_channel(&g_offers[i], g_drivers[d]);
    if (!g_nch) kprintf("[VMBUS] No channel open\n");
    __atomic_store_n(&g_ready, true, __ATOMIC_RELEASE);
    return g_nch > 0;
}

UINT32 VmbusChannelMmioMegabytes(const VmbusChannel *ch) { return ch->mmio_mb; }

bool VmbusReferenceTime(UINT64 *t)
{
    if (!g_ref_count) return false;
    *t = rdmsr(HV_MSR_TIME_REF_COUNT);
    return true;
}

static void signal_host(VmbusChannel *ch)
{
    if (!ch->dedicated)
        __atomic_fetch_or((volatile UINT32 *)(g_int_page + VMBUS_PAGE / 2) + ch->relid / 32,
                          1u << (ch->relid % 32), __ATOMIC_SEQ_CST);
    hv_call(HVCALL_SIGNAL_EVENT | HV_HYPERCALL_FAST, ch->conn_id, 0);
}

bool VmbusSend(VmbusChannel *ch, const void *data, UINT32 len, UINT64 trans_id, bool want_completion)
{
    bool sig = false;
    if (__atomic_load_n(&ch->gone, __ATOMIC_ACQUIRE)) return false;
    if (!vm_ring_write(&ch->out, data, len, trans_id,
                       want_completion ? VM_PKT_FLAG_COMPLETION_REQUESTED : 0, &sig))
        return false;
    if (sig) signal_host(ch);
    return true;
}

bool VmbusSendGpa(VmbusChannel *ch, const void *data, UINT32 len, UINT64 trans_id,
                  const void *buf, UINT32 buf_len)
{
    VmGpaRange g;
    UINT64 pa = phys(buf);
    UINT32 off = (UINT32)(pa & (VMBUS_PAGE - 1));
    UINT32 pages = (off + buf_len + VMBUS_PAGE - 1) / VMBUS_PAGE;
    if (!buf_len || pages > VM_GPA_MAX_PAGES || __atomic_load_n(&ch->gone, __ATOMIC_ACQUIRE)) return false;
    g.reserved = 0;
    g.range_count = 1;
    g.len = buf_len;
    g.offset = off;
    for (UINT32 i = 0; i < pages; i++) g.pfn[i] = (pa >> 12) + i;
    bool sig = false;
    if (!vm_ring_write_typed(&ch->out, VM_PKT_GPA_DIRECT, &g, vm_gpa_len(pages), data, len, trans_id,
                             VM_PKT_FLAG_COMPLETION_REQUESTED, &sig))
        return false;
    if (sig) signal_host(ch);
    return true;
}

bool VmbusSendCompletion(VmbusChannel *ch, const void *data, UINT32 len, UINT64 trans_id)
{
    bool sig = false;
    if (__atomic_load_n(&ch->gone, __ATOMIC_ACQUIRE)) return false;
    if (!vm_ring_write_typed(&ch->out, VM_PKT_COMP, NULL, 0, data, len, trans_id, 0, &sig)) return false;
    if (sig) signal_host(ch);
    return true;
}

bool VmbusCreateGpadl(VmbusChannel *ch, void *buf, UINT32 len, UINT32 *gpadl)
{
    bool waits_here = !__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE) || (g_thread && sched_current() == g_thread);
    if (!waits_here || !len || (len & (VMBUS_PAGE - 1)) || ch->ngpadl >= 4) return false;
    *gpadl = gpadl_create(ch->relid, phys(buf), len / VMBUS_PAGE, ch->drv->name);
    if (*gpadl) ch->gpadl[ch->ngpadl++] = *gpadl;
    return *gpadl != 0;
}

/* Read the channel's inbound ring (@ch->reading held) */
static void read_channel(VmbusChannel *ch)
{
    VmPacketDesc d;
    UINT32 len, hlen = 0;
    bool sig = false, any = false;
    for (int n = 0; n < 64 && vm_ring_read_head(&ch->in, &d, ch->head, PKT_MAX, &hlen, ch->pkt, PKT_MAX, &len, &sig);
         n++) {
        any |= sig;
        UINT32 got = len < PKT_MAX ? len : PKT_MAX;
        if (d.type == VM_PKT_DATA_INBAND)
            ch->drv->packet(ch->ctx, ch->pkt, got, d.trans_id);
        else if (d.type == VM_PKT_COMP && ch->drv->completion)
            ch->drv->completion(ch->ctx, ch->pkt, got, d.trans_id);
        else if (d.type == VM_PKT_XFER_PAGES && ch->drv->xfer && hlen >= 8) {
            /* the transfer page set's ID (16 bits), whether the sender owns it, a reserved byte, the count */
            UINT32 count = *(const UINT32 *)(ch->head + 4), fit = (hlen - 8) / sizeof(VmbusXferRange);
            ch->drv->xfer(ch->ctx, (const VmbusXferRange *)(ch->head + 8), count < fit ? count : fit,
                          ch->pkt, got, d.trans_id);
        }
    }
    if (any) signal_host(ch);
}

/* Wait for the channel's reader to finish.  A thread gives its CPU away
 * (sched_yield lets the other CPUs into the kernel: the reader may be a
 * thread switched out in the middle of the ring, which needs the kernel
 * lock back to finish); before the scheduler runs, or with interrupts
 * off, it spins */
static void wait_reader(VmbusChannel *ch)
{
    while (__atomic_exchange_n(&ch->reading, 1, __ATOMIC_ACQUIRE)) {
        if (interrupts_enabled() && sched_current()) sched_yield();
        else pause_cpu();
    }
}

void VmbusPollChannel(VmbusChannel *ch)
{
    wait_reader(ch);
    if (!__atomic_load_n(&ch->gone, __ATOMIC_ACQUIRE)) read_channel(ch);
    __atomic_store_n(&ch->reading, 0, __ATOMIC_RELEASE);
}

void VmbusPoll(void)
{
    if (!__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE)) return;
    for (int i = 0; i < g_nch; i++) {
        VmbusChannel *ch = g_ch[i];
        if (__atomic_exchange_n(&ch->reading, 1, __ATOMIC_ACQUIRE)) continue;   /* (its driver reads it) */
        read_channel(ch);
        __atomic_store_n(&ch->reading, 0, __ATOMIC_RELEASE);
        if (ch->drv->tick && ch->ctx) ch->drv->tick(ch->ctx);
    }
}

/* The host took channel @relid away (the device was removed from the VM's
 * settings): its driver lets go, the channel is closed, its buffers
 * handed back, and the relid released for a device added later.  Its
 * memory is kept (a driver thread may still hold the channel: its sends
 * go nowhere, its reads find nothing) */
static void rescind(UINT32 relid)
{
    int i = 0;
    while (i < g_nch && g_ch[i]->relid != relid) i++;
    if (i == g_nch) return;
    VmbusChannel *ch = g_ch[i];
    kprintf("[VMBUS] %s: removed by the host (channel %u)\n", ch->drv->name, relid);
    wait_reader(ch);
    __atomic_store_n(&ch->gone, true, __ATOMIC_RELEASE);
    __atomic_store_n(&ch->reading, 0, __ATOMIC_RELEASE);
    g_ch[i] = g_ch[--g_nch];
    if (ch->drv->removed && ch->ctx) ch->drv->removed(ch->ctx);

    UINT8 msg[240];
    UINT32 close[3] = { CHMSG_CLOSECHANNEL, 0, relid };
    post_message(close, sizeof(close));
    for (int k = 0; k < ch->ngpadl; k++) {
        UINT32 td[4] = { CHMSG_GPADL_TEARDOWN, 0, relid, ch->gpadl[k] };
        if (!post_message(td, sizeof(td))) wait_reply(msg, CHMSG_GPADL_TORNDOWN, 8, ch->gpadl[k], 1000);
    }
    UINT32 rel[3] = { CHMSG_RELID_RELEASED, 0, relid };
    post_message(rel, sizeof(rel));
}

/* An offer or a rescind after VmbusInit: a device added or removed */
static void host_message(UINT8 *msg)
{
    UINT32 type = ((ChHeader *)msg)->msgtype;
    if (type == CHMSG_RESCIND_OFFER) { rescind(*(const UINT32 *)(msg + 8)); return; }
    if (type != CHMSG_OFFERCHANNEL) return;
    Offer o;
    if (!take_offer((ChOffer *)msg, &o)) return;
    for (UINT32 d = 0; d < sizeof(g_drivers) / sizeof(g_drivers[0]); d++)
        if (!memcmp(o.type, g_drivers[d]->type, 16)) {
            if (g_nch < MAX_CHANNELS) open_channel(&o, g_drivers[d]);
            else kprintf("[VMBUS] %s: no room for another channel\n", g_drivers[d]->name);
        }
}

/* "vmbus": what the host sends, as its interrupt says (and every tick, in
 * case one was missed) */
static void vmbus_thread(void *arg)
{
    (void)arg;
    bkl_release();
    for (;;) {
        sched_sleep_until_tsc(&g_kick, sched_tick_tsc(sched_ticks() + 1));
        __atomic_store_n(&g_kick, 0, __ATOMIC_RELEASE);
        UINT8 msg[240];
        while (g_nkept) {
            memcpy(msg, g_kept[0], 240);
            memmove(g_kept[0], g_kept[1], (size_t)--g_nkept * 240);
            host_message(msg);
        }
        while (take_message(msg)) host_message(msg);
        VmbusPoll();
    }
}

void VmbusStart(void)
{
    if (!__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE) || g_thread) return;
    g_thread = sched_create_thread("vmbus", vmbus_thread, NULL, PRIO_DEVICE);
}
