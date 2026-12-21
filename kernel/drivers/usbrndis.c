/*
 * usbrndis.c — USB RNDIS network adapters: a phone sharing its connection
 *
 * RNDIS (Remote NDIS) is the protocol Android phones speak when USB
 * tethering is switched on, and the one QEMU's usb-net device speaks:
 * a communications interface (wireless-controller class E0/01/03, or a
 * CDC control interface 02/02/FF) carrying encapsulated NDIS messages
 * on endpoint 0, and a CDC data interface (class 0A) whose bulk pair
 * carries REMOTE_NDIS_PACKET_MSG-wrapped Ethernet frames.
 *
 * The control channel: INITIALIZE, QUERY (the MAC, the link), SET (the
 * packet filter — nothing flows until it is set — and the multicast
 * list), KEEPALIVE.  Real phones differ from QEMU's tidy gadget: the
 * medium is polled (indications may never come), the stack is given
 * its link once the control channel is proven alive even if the
 * medium still says disconnected (traffic is what flips it), and a
 * phone that re-enumerates when tethering toggles rebinds into the
 * same adapter, which also stays listed while the phone is away.
 * The data
 * channel is polled: a thread here drains the bulk IN pipe into a frame
 * queue, and net.c's NetAdapter receive() takes one plain Ethernet frame
 * at a time (the same shape netvsc.c gives the stack over VMBus — the
 * RNDIS message layer is shared with it in spirit, the transport is
 * USB).  Attaching is NetAttach(), so net.c restarts DHCP on us and the
 * adapter shows in ipconfig and Settings like any other.
 */

#include "usb.h"
#include "../net/net.h"
#include "../mm/vmm.h"
#include "../lib/string.h"
#include "../ke/printf.h"
#include "../ke/scheduler.h"
#include "../ke/smp.h"
#include "../arch/x86_64/cpu.h"
#include "../arch/x86_64/apic.h"

/* RNDIS messages (the transport-independent layer; see netvsc.c) */
#define RNDIS_PACKET_MSG     0x00000001u
#define RNDIS_INITIALIZE     0x00000002u
#define RNDIS_HALT           0x00000003u
#define RNDIS_QUERY          0x00000004u
#define RNDIS_SET            0x00000005u
#define RNDIS_RESET          0x00000006u
#define RNDIS_INDICATE       0x00000007u
#define RNDIS_KEEPALIVE      0x00000008u
#define RNDIS_CMPLT          0x80000000u
#define RNDIS_STATUS_SUCCESS 0x00000000u
#define RNDIS_STATUS_MEDIA_CONNECT    0x4001000Bu
#define RNDIS_STATUS_MEDIA_DISCONNECT 0x4001000Cu

/* OIDs this driver uses */
#define OID_GEN_MEDIA_CONNECT_STATUS  0x00010114u
#define OID_GEN_CURRENT_PACKET_FILTER 0x0001010Eu
#define OID_802_3_PERMANENT_ADDRESS   0x01010101u
#define OID_802_3_CURRENT_ADDRESS     0x01010102u
#define OID_802_3_MULTICAST_LIST      0x01010103u

#define NDIS_PACKET_TYPE_ALL          0x0000000Fu  /* directed|multicast|all-multicast|broadcast */

#define RNDIS_PKT_HDR   44u        /* REMOTE_NDIS_PACKET_MSG before the frame */
#define RNDIS_MAX_XFER  0x4000u    /* what we offer as MaxTransferSize */
#define PIPE_BYTES      65536u     /* bulk pipe DMA: a whole transfer of packets */
#define RXQ             32         /* frames waiting for net.c */

typedef struct {
    UsbDev  *usb;
    UINT8    comm_iface;
    UINT8    data_iface;
    UsbPipe *in, *out;
    UINT32   req_id;
    UINT8    mac[6];
    volatile int link;             /* the medium says it is connected */
    volatile int media;            /* last OID_GEN_MEDIA_CONNECT_STATUS: 0 connected, 1 disconnected, -1 never answered */
    bool     init_ok;              /* INITIALIZE completed */
    bool     filter_ok;            /* packet filter SET accepted */
    bool     mcast_ok;             /* multicast list SET accepted */
    bool     ctrl_alive;           /* the control channel answered lately */
    UINT32   gen;                  /* binding generation: stale threads retire */
    bool     dead;
    bool     attached;
    volatile int bind_state;       /* 0 idle, 1 queued, 2 binding (worker), 3 bound, 4 failed/aborted */
    UsbDev  *bind_dev;             /* the device UsbBind was registered on */
    UINT8   *rxbuf;                /* one bulk IN transfer, parsed for packets */
    UINT8   *txbuf;                /* one packet message + frame */
    UINT8    rx_frame[RXQ][1600];
    UINT16   rx_len[RXQ];
    volatile UINT32 rx_head, rx_tail;   /* head: this driver; tail: net.c */
    UINT64   stat_rx, stat_tx;
} Rndis;

static Rndis *g_rndis;             /* one tethered adapter at a time */

/* Deferred binds.  UsbRndisProbe runs on the usb thread, inside
 * enumeration: it must never wait on the device there.  The bind's
 * synchronous control transfers used to run inline in the probe, and
 * against a real phone — which re-enumerates several times while its
 * tethering function comes up, its RNDIS function not answering for
 * stretches of that — the usb thread spent the whole storm inside
 * transfer waits, so nothing else could enumerate (a replugged mouse
 * never even lit up) and the machine looked frozen.  The probe now
 * only claims the interface and queues the device; this worker runs
 * the bind serially, where its bounded waits block nobody. */
#define BINDQ 4
static struct { UsbDev *dev; UINT8 iface; } g_bindq[BINDQ];
static volatile int g_bindq_head, g_bindq_tail;   /* head: worker; tail: probe */
static bool g_bind_thread_up;

static bool bindq_push(UsbDev *d, UINT8 iface)
{
    int tail = g_bindq_tail;
    if (tail - g_bindq_head >= BINDQ) return false;      /* full: a replug retries */
    g_bindq[tail % BINDQ].dev = d;
    g_bindq[tail % BINDQ].iface = iface;
    __atomic_store_n(&g_bindq_tail, tail + 1, __ATOMIC_RELEASE);
    return true;
}

static bool bindq_pop(UsbDev **d, UINT8 *iface)
{
    int head = g_bindq_head;
    if (head == __atomic_load_n(&g_bindq_tail, __ATOMIC_ACQUIRE)) return false;
    *d = g_bindq[head % BINDQ].dev;
    *iface = g_bindq[head % BINDQ].iface;
    __atomic_store_n(&g_bindq_head, head + 1, __ATOMIC_RELEASE);
    return true;
}

static void wr32(UINT8 *p, UINT32 v) { memcpy(p, &v, 4); }
static UINT32 rd32(const UINT8 *p) { UINT32 v; memcpy(&v, p, 4); return v; }

static void wait_ms(int ms)
{
    if (interrupts_enabled() && sched_current()) sched_sleep_until(NULL, sched_ticks() + (UINT64)(ms + 9) / 10 + 1);
    else udelay((UINT64)ms * 1000);
}

/* ---- the control channel: one encapsulated request, one response ---- */

/* Send @msg and read its completion into @resp; the completion's length,
 * or -1.  RNDIS completions can lag the command, so poll the response
 * request for a while (a phone answers in ms; the wait is bounded). */
static int rndis_cmd(Rndis *r, const UINT8 *msg, UINT32 msg_len, UINT8 *resp, UINT32 resp_cap)
{
    if (UsbControl(r->usb, 0x21, 0x00, 0, r->comm_iface, (UINT16)msg_len, (void *)msg) < 0)
        return -1;
    /* Bounded by elapsed time (~600 ms), not by a round count: against
     * a gadget that answers slowly or not at all, each GET_RESPONSE is
     * itself a control transfer with its own timeout, and 200 rounds
     * of those once added up to minutes of waiting in the caller. */
    UINT64 end = sched_ticks() + 60;                     /* ticks are 10 ms */
    for (int i = 0; i < 400 && sched_ticks() < end; i++) {
        int n = UsbControl(r->usb, 0xA1, 0x01, 0, r->comm_iface, (UINT16)resp_cap, resp);
        if (n >= 8 && rd32(resp) != 0) return n;
        if (UsbDevGone(r->usb)) return -1;
        wait_ms(5);
    }
    return -1;
}

/* QUERY one OID into @out (at most @cap bytes); its length, or -1.
 * REMOTE_NDIS_QUERY_MSG (28 bytes): type, length, RequestId, Oid,
 * InformationBufferLength, InformationBufferOffset, DeviceVcHandle.
 * Buffer offsets are relative to the RequestId field.  The offset of
 * an empty input buffer must stay 0: some devices (QEMU's usb-net)
 * reject offset+8 >= message length with a stall.  The completion
 * (24 bytes) carries Status at 12, then length/offset the same way. */
static int rndis_query(Rndis *r, UINT32 oid, void *out, UINT32 cap)
{
    UINT8 msg[28], resp[1024];
    memset(msg, 0, sizeof(msg));
    wr32(msg + 0, RNDIS_QUERY);
    wr32(msg + 4, 28);
    wr32(msg + 8, ++r->req_id);
    wr32(msg + 12, oid);
    int n = rndis_cmd(r, msg, 28, resp, sizeof(resp));
    if (n < 24 || rd32(resp) != (RNDIS_QUERY | RNDIS_CMPLT) || rd32(resp + 12) != RNDIS_STATUS_SUCCESS) {
        kprintf("[RNDIS] query %08x failed (%d)\n", oid, n);
        return -1;
    }
    UINT32 len = rd32(resp + 16), off = rd32(resp + 20);
    if (off + 8 > (UINT32)n || off + 8 + len > (UINT32)n) return -1;
    if (len > cap) len = cap;
    memcpy(out, resp + off + 8, len);
    return (int)len;
}

/* SET one OID from a byte buffer; true on a success completion.
 * REMOTE_NDIS_SET_MSG: the 28-byte header, then the value; the
 * InformationBufferOffset is relative to the RequestId field. */
static bool rndis_set_buf(Rndis *r, UINT32 oid, const void *buf, UINT32 len)
{
    UINT8 msg[64], resp[64];
    if (len > sizeof(msg) - 28) return false;
    memset(msg, 0, sizeof(msg));
    wr32(msg + 0, RNDIS_SET);
    wr32(msg + 4, 28 + len);
    wr32(msg + 8, ++r->req_id);
    wr32(msg + 12, oid);
    wr32(msg + 16, len);               /* InformationBufferLength */
    wr32(msg + 20, 20);                /* offset from RequestId -> byte 28 */
    memcpy(msg + 28, buf, len);
    int n = rndis_cmd(r, msg, 28 + len, resp, sizeof(resp));
    return n >= 16 && rd32(resp) == (RNDIS_SET | RNDIS_CMPLT) && rd32(resp + 12) == RNDIS_STATUS_SUCCESS;
}

/* SET one OID from a 4-byte value; true on a success completion */
static bool rndis_set_u32(Rndis *r, UINT32 oid, UINT32 value)
{
    return rndis_set_buf(r, oid, &value, 4);
}

static bool rndis_keepalive(Rndis *r)
{
    UINT8 msg[12], resp[64];
    memset(msg, 0, sizeof(msg));
    wr32(msg + 0, RNDIS_KEEPALIVE);
    wr32(msg + 4, 12);
    wr32(msg + 8, ++r->req_id);
    int n = rndis_cmd(r, msg, 12, resp, sizeof(resp));
    return n >= 16 && rd32(resp) == (RNDIS_KEEPALIVE | RNDIS_CMPLT) && rd32(resp + 12) == RNDIS_STATUS_SUCCESS;
}

/* ---- bring-up: INITIALIZE, learn the MAC and the link, open the tap ---- */

static bool rndis_initialize(Rndis *r)
{
    UINT8 msg[24], resp[256];
    memset(msg, 0, sizeof(msg));
    wr32(msg + 0, RNDIS_INITIALIZE);
    wr32(msg + 4, 24);
    wr32(msg + 8, ++r->req_id);
    wr32(msg + 12, 1);                 /* MajorVersion */
    wr32(msg + 16, 1);                 /* MinorVersion */
    wr32(msg + 20, RNDIS_MAX_XFER);
    int n = rndis_cmd(r, msg, 24, resp, sizeof(resp));
    if (n < 52 || rd32(resp) != (RNDIS_INITIALIZE | RNDIS_CMPLT) || rd32(resp + 12) != RNDIS_STATUS_SUCCESS) {
        kprintf("[RNDIS] %s: INITIALIZE failed (%d)\n", UsbDevName(r->usb), n);
        return false;
    }
    r->init_ok = true;
    r->ctrl_alive = true;              /* (it just answered) */
    kprintf("[RNDIS] %s: initialized (device flags %08x, max transfer %u)\n",
            UsbDevName(r->usb), rd32(resp + 24), rd32(resp + 36));
    return true;
}

/* ---- the state the user can photograph (ipconfig) and the log ---- */

static const char *rndis_media_str(const Rndis *r)
{
    if (r->dead) return "gone";
    if (r->media == 0) return "connected";
    if (r->media == 1) return "disconnected";
    return "unknown";
}

/* The one-line state summary, mirrored to the serial/boot log */
static void rndis_log_state(Rndis *r, const char *when)
{
    kprintf("[RNDIS] state (%s): init=%s filter=%s mcast=%s media=%s "
            "ctrl=%s\n",
            when, r->init_ok ? "ok" : "fail", r->filter_ok ? "ok" : "fail",
            r->mcast_ok ? "ok" : "fail", rndis_media_str(r),
            r->ctrl_alive ? "alive" : "silent");
}

/* For Terminal's ipconfig: the same summary plus the DHCP state the
 * stack reports.  False when this system's adapter is not the RNDIS
 * one (or no phone ever bound). */
bool UsbRndisStateLine(char *buf, UINT32 cap, const char *adapter,
                       const char *dhcp)
{
    Rndis *r = g_rndis;
    if (!r || !adapter || strcmp(adapter, "USB RNDIS (tethered phone)"))
        return false;
    /* filter=skip: the gadget refused the packet-filter SET (Samsung
     * does) yet bound DHCP anyway — the refusal is cosmetic there, and
     * the state line should not cry failure over a working link. */
    const char *filter = r->filter_ok ? "ok"
                         : (dhcp && !strcmp(dhcp, "bound")) ? "skip" : "fail";
    ksnprintf(buf, cap, "init=%s filter=%s media=%s dhcp=%s",
              r->init_ok ? "ok" : "fail", filter,
              rndis_media_str(r), dhcp ? dhcp : "?");
    buf[cap - 1] = 0;
    return true;
}

/* Open the tap: the packet filter and the multicast list.  Android
 * gadgets hold the link down until the filter is set, so this runs on
 * every (re)bind and again whenever the medium comes up.  A refused
 * SET is logged, never fatal: gadgets differ in what they accept. */
static void rndis_open_tap(Rndis *r)
{
    static const UINT8 all_mcast[6] = { 0x01, 0x00, 0x5E, 0x00, 0x00, 0x00 };
    /* 0x0F asks for promiscuous too; a gadget that refuses it (the
     * user's Samsung does) usually takes the plain 0x0B — directed,
     * broadcast, all-multicast.  This runs on every (re)bind and again
     * whenever the medium comes up (see rndis_poll_media), which is
     * also the retry the refusal needs: some gadgets only accept the
     * SET once their link is up. */
    r->filter_ok = rndis_set_u32(r, OID_GEN_CURRENT_PACKET_FILTER,
                                 NDIS_PACKET_TYPE_ALL);
    if (!r->filter_ok) {
        kprintf("[RNDIS] %s: packet filter 0x0F refused; trying 0x0B\n",
                UsbDevName(r->usb));
        r->filter_ok = rndis_set_u32(r, OID_GEN_CURRENT_PACKET_FILTER, 0x0Bu);
    }
    if (!r->filter_ok)
        kprintf("[RNDIS] %s: packet filter SET refused\n", UsbDevName(r->usb));
    r->mcast_ok = rndis_set_buf(r, OID_802_3_MULTICAST_LIST,
                                all_mcast, sizeof(all_mcast));
    if (!r->mcast_ok)
        kprintf("[RNDIS] %s: multicast list SET refused\n", UsbDevName(r->usb));
}

/* Ask the medium where it stands; on a change, say so, and when it
 * comes up re-open the tap (gadgets reset their filter state). */
static void rndis_poll_media(Rndis *r)
{
    UINT32 v = 0xFFFFFFFFu;
    if (rndis_query(r, OID_GEN_MEDIA_CONNECT_STATUS, &v, 4) != 4) return;
    r->ctrl_alive = true;
    int m = (v == 0) ? 0 : 1;
    if (m == r->media) return;
    r->media = m;
    r->link = (m == 0);
    kprintf("[RNDIS] %s: media %s (polled)\n", UsbDevName(r->usb),
            m == 0 ? "connected" : "disconnected");
    if (m == 0) rndis_open_tap(r);
    rndis_log_state(r, "media change");
}

/* The link the stack sees.  The medium's own word is best, but a real
 * phone may keep reporting "disconnected" until traffic flows — and no
 * traffic flows until DHCP runs, which needs the link up.  So when the
 * control channel is demonstrably alive and the tap is open, the stack
 * gets its link and DHCP gets its chance; the medium's true state
 * stays on display in the RNDIS state line either way. */
static bool rndis_effective_link(Rndis *r)
{
    if (!r || r->dead) return false;
    if (r->media == 0) return true;
    /* The packet filter is NOT part of the proof any more: the user's
     * Samsung refuses the SET outright yet passes traffic, so gating
     * DHCP on filter_ok would keep a working phone offline.  Init
     * done + the control channel answering is proof enough. */
    return r->init_ok && r->ctrl_alive;
}

/* ---- the data channel ---- */

/* Parse one bulk IN transfer: packet messages back to back; queue each
 * frame for net.c.  Indicate-status messages update the link. */
static void rndis_parse_rx(Rndis *r, const UINT8 *buf, int total)
{
    int off = 0;
    while (off + 8 <= total) {
        UINT32 type = rd32(buf + off), mlen = rd32(buf + off + 4);
        if (mlen < 8 || off + (int)mlen > total) break;
        if (type == RNDIS_PACKET_MSG && mlen >= RNDIS_PKT_HDR) {
            UINT32 doff = rd32(buf + off + 8), dlen = rd32(buf + off + 12);
            if (doff + 8 <= mlen && doff + 8 + dlen <= mlen && dlen >= 14 && dlen <= 1518) {
                UINT32 head = r->rx_head;
                if (head - r->rx_tail < RXQ) {
                    memcpy(r->rx_frame[head % RXQ], buf + off + doff + 8, dlen);
                    r->rx_len[head % RXQ] = (UINT16)dlen;
                    __atomic_store_n(&r->rx_head, head + 1, __ATOMIC_RELEASE);
                    r->stat_rx++;
                }
            }
        } else if (type == RNDIS_INDICATE && mlen >= 20) {
            UINT32 status = rd32(buf + off + 8);
            if (status == RNDIS_STATUS_MEDIA_CONNECT)    { r->link = 1; r->media = 0; kprintf("[RNDIS] %s: link up (indicated)\n", UsbDevName(r->usb)); }
            if (status == RNDIS_STATUS_MEDIA_DISCONNECT) { r->link = 0; r->media = 1; kprintf("[RNDIS] %s: link down (indicated)\n", UsbDevName(r->usb)); }
        }
        off += (int)mlen;
    }
}

/* The receive thread: keep the bulk IN pipe fed, keep the device
 * alive, and poll the medium (a phone may never send an indication;
 * its answer to the media QUERY is the only word we get).  The thread
 * works on the binding it was born into: pipes and device are captured
 * up front, and the generation check retires it when the adapter is
 * rebound to a re-enumerated phone, so a stale thread never touches
 * the new binding's pipes. */
static void rndis_rx_thread(void *arg)
{
    Rndis *r = arg;
    UINT32 gen = r->gen;
    UsbDev *usb = r->usb;
    UsbPipe *in = r->in;
    UINT64 last_ka = sched_ticks(), last_media = sched_ticks();
    while (gen == r->gen && !r->dead && !UsbDevGone(usb)) {
        /* Hand the kernel lock to whoever is halted waiting for it:
         * the network thread this driver feeds can otherwise starve
         * behind the USB threads' lock traffic (it halts in raw_lock
         * and loses the re-acquire race to spinning CPUs). */
        bkl_relax();
        UINT64 iter_start = sched_ticks();
        bool stalled = false;
        int n = UsbBulkPoll(in, r->rxbuf, PIPE_BYTES, 1000, &stalled);
        if (stalled) {
            /* A stalled pipe on a phone that is mid-re-enumeration can
             * fail the reset and the next poll instantly, forever:
             * back off instead of hot-looping on it. */
            UsbPipeReset(in);
            wait_ms(50);
            continue;
        }
        if (n <= 0 && sched_ticks() == iter_start) {
            /* The poll returned at once (a dead pipe does): do not
             * spin on it — the loop's other exits (gone, generation)
             * end a truly finished thread, this paces a sick one. */
            wait_ms(10);
            continue;
        }
        if (n > 0 && gen == r->gen) rndis_parse_rx(r, r->rxbuf, n);
        if (sched_ticks() - last_media >= 200) {       /* ~2 s */
            last_media = sched_ticks();
            if (gen == r->gen && !UsbDevGone(usb)) rndis_poll_media(r);
        }
        if (sched_ticks() - last_ka >= 400) {          /* ~4 s (ticks are 10 ms) */
            last_ka = sched_ticks();
            if (!rndis_keepalive(r)) {
                r->ctrl_alive = false;
                kprintf("[RNDIS] %s: keepalive unanswered\n", UsbDevName(usb));
            } else r->ctrl_alive = true;
        }
    }
    sched_exit_current();
}

/* ---- the NetAdapter net.c runs ---- */

static const char *rndis_name(void) { return "USB RNDIS (tethered phone)"; }

static void rndis_mac(UINT8 mac[6])
{
    if (g_rndis) memcpy(mac, g_rndis->mac, 6);
    else memset(mac, 0, 6);
}

static bool rndis_link_up(void) { return rndis_effective_link(g_rndis); }

static bool rndis_transmit(const void *frame, UINT16 len)
{
    Rndis *r = g_rndis;
    if (!r || !rndis_effective_link(r) || len > 1518) return false;
    memset(r->txbuf, 0, RNDIS_PKT_HDR);
    wr32(r->txbuf + 0, RNDIS_PACKET_MSG);
    wr32(r->txbuf + 4, RNDIS_PKT_HDR + len);
    wr32(r->txbuf + 8, RNDIS_PKT_HDR - 8);          /* DataOffset, from its own field */
    wr32(r->txbuf + 12, len);
    memcpy(r->txbuf + RNDIS_PKT_HDR, frame, len);
    bool stalled = false;
    int n = UsbBulk(r->out, r->txbuf, RNDIS_PKT_HDR + len, 2000, &stalled);
    if (stalled) UsbPipeReset(r->out);
    if (n == (int)(RNDIS_PKT_HDR + len)) { r->stat_tx++; return true; }
    return false;
}

static int rndis_receive(void *buf, int cap)
{
    Rndis *r = g_rndis;
    if (!r) return 0;
    UINT32 tail = r->rx_tail;
    if (tail == __atomic_load_n(&r->rx_head, __ATOMIC_ACQUIRE)) return 0;
    int len = r->rx_len[tail % RXQ];
    if (len > cap) len = cap;
    memcpy(buf, r->rx_frame[tail % RXQ], (size_t)len);
    __atomic_store_n(&r->rx_tail, tail + 1, __ATOMIC_RELEASE);
    return len;
}

static const NetAdapter g_rndis_adapter = { rndis_name, rndis_mac, rndis_link_up, rndis_transmit, rndis_receive };

static void rndis_gone(void *inst)
{
    Rndis *r = inst;
    /* A removal notice for a binding this struct has already moved
     * past (the phone re-enumerated and rebound first) must not tear
     * down the live binding: only act when the device the struct is
     * bound to is the one that is gone. */
    if (r->usb && !UsbDevGone(r->usb)) return;
    r->dead = true;
    r->gen++;                          /* retire a bind still in flight on the worker, too */
    if (r->bind_state == 2) r->bind_state = 4;
    r->link = 0;
    r->media = 1;                      /* disconnected, as ipconfig shows */
    r->ctrl_alive = false;
    /* The adapter stays attached and g_rndis stays set: ipconfig keeps
     * listing the adapter (media disconnected) while the phone is
     * away, and a re-enumerated phone rebinds into this same adapter
     * instead of stacking a second one. */
    kprintf("[RNDIS] %s: unplugged (%llu frames in, %llu out)\n", UsbDevName(r->usb),
            (unsigned long long)r->stat_rx, (unsigned long long)r->stat_tx);
    UsbPhaseNote("rndis-gone", UsbDevName(r->usb));
    rndis_log_state(r, "unplugged");
    /* (the Rndis stays allocated: the net thread may still hold it) */
}

/* ---- probe ---- */

/* Find the data interface (class 0A) and its bulk pair in the whole
 * configuration; switch its alternate setting when the endpoints live
 * there (the gadget pattern: alt 0 empty, alt 1 the pair).  Opens the
 * pipes into @r; true when both are open. */
static bool rndis_open_data(Rndis *r)
{
    int clen = 0;
    const UINT8 *cfg = UsbDevConfig(r->usb, &clen);
    if (!cfg) return false;
    for (int pass = 0; pass < 2; pass++) {
        for (int off = 0; off + 9 <= clen && cfg[off] >= 2; off += cfg[off]) {
            const UINT8 *p = &cfg[off];
            if (p[1] != USB_DT_INTERFACE || p[0] < 9 || p[5] != 0x0A) continue;
            /* this interface, this alternate: its endpoint descriptors */
            const UINT8 *ein = NULL, *eout = NULL;
            int end = off + p[0];
            while (end + 2 <= clen && cfg[end] >= 2 && cfg[end + 1] != USB_DT_INTERFACE) {
                const UINT8 *e = &cfg[end];
                if (e[1] == USB_DT_ENDPOINT && e[0] >= 7 && (e[3] & 3) == 2) {
                    if (e[2] & 0x80) { if (!ein) ein = e; }
                    else             { if (!eout) eout = e; }
                }
                end += cfg[end];
            }
            if (!ein || !eout) {
                /* no endpoints on this setting: the pair is on another
                 * alternate — switch to it and look again */
                if (pass == 0 && p[3] == 0) {
                    for (int o2 = off + p[0]; o2 + 9 <= clen && cfg[o2] >= 2; o2 += cfg[o2])
                        if (cfg[o2 + 1] == USB_DT_INTERFACE && cfg[o2 + 2] == p[2] && cfg[o2 + 3] != 0) {
                            if (UsbSetInterface(r->usb, p[2], cfg[o2 + 3])) {
                                r->data_iface = p[2];
                                break;
                            }
                        }
                }
                continue;
            }
            r->data_iface = p[2];
            r->in  = UsbOpenPipe(r->usb, ein, PIPE_BYTES);
            r->out = UsbOpenPipe(r->usb, eout, PIPE_BYTES);
            /* The receive thread waits on the IN pipe for as long as a
             * second at a time: it must sleep between polls (patient),
             * not spin — a spinning wait holds the kernel lock and
             * starves the network thread it feeds.  keep leaves a
             * timed-out IN transfer queued for the next poll. */
            UsbPipeSetPatient(r->in, true, true);
            UsbPipeSetPatient(r->out, true, false);
            return r->in && r->out;
        }
        /* after a SET_INTERFACE the descriptor bytes are the same; the
         * second pass simply re-reads them with the new setting live */
        if (!r->in) continue;
    }
    return false;
}

/* The bind itself — the old probe body, moved to the worker thread.
 * Every step is a bounded wait, and between steps the worker checks
 * that its device is still there and its generation still current: a
 * phone that vanishes mid-bind (its next re-enumeration step) aborts
 * the bind quietly instead of leaving anything wedged. */
static void rndis_bind(UsbDev *d, UINT8 comm_iface)
{
    Rndis *r = g_rndis;
    if (!r) return;
    /* A live binding to a present device wins; the queue should never
     * have offered this arrival, but never tear a working link down. */
    if (r->usb && r->usb != d && !r->dead && !UsbDevGone(r->usb)) return;
    bool reuse = r->attached || r->bind_dev != NULL;
    if (reuse)
        kprintf("[RNDIS] %s: rebinding the adapter to the re-enumerated "
                "phone\n", UsbDevName(d));
    r->gen++;                           /* retire the old receive thread */
    UINT32 gen = r->gen;
    r->bind_state = 2;
    r->usb = d;
    r->comm_iface = comm_iface;
    r->req_id = 0x4000;
    r->in = r->out = NULL;
    r->dead = false;
    r->link = 0;
    r->media = -1;
    r->init_ok = r->filter_ok = r->mcast_ok = r->ctrl_alive = false;
    r->rx_head = r->rx_tail = 0;
    if (r->bind_dev != d) {             /* removal notices, from now on */
        UsbBind(d, r, rndis_gone);
        r->bind_dev = d;
    }
    UsbPhaseNote("rndis-bind-begin", UsbDevName(d));

#define RNDIS_BIND_ABORT()                                                  \
    do {                                                                    \
        if (gen != r->gen || r->dead || UsbDevGone(d)) {                    \
            kprintf("[RNDIS] %s: bind aborted — the device went away\n",    \
                    UsbDevName(d));                                         \
            UsbPhaseNote("rndis-bind-aborted", UsbDevName(d));              \
            r->bind_state = 4;                                              \
            return;                                                         \
        }                                                                   \
    } while (0)

    if (!rndis_open_data(r)) {
        kprintf("[RNDIS] %s: no usable data interface\n", UsbDevName(d));
        goto fail;
    }
    UsbPhaseNote("rndis-data-open", UsbDevName(d));
    RNDIS_BIND_ABORT();
    if (!rndis_initialize(r)) goto fail;
    UsbPhaseNote("rndis-initialized", UsbDevName(d));
    RNDIS_BIND_ABORT();
    /* The tap opens before anything else is asked of the gadget:
     * Android keeps its link down until the packet filter is set. */
    rndis_open_tap(r);
    UsbPhaseNote("rndis-tap-open", UsbDevName(d));
    RNDIS_BIND_ABORT();
    if (rndis_query(r, OID_802_3_PERMANENT_ADDRESS, r->mac, 6) != 6 &&
        rndis_query(r, OID_802_3_CURRENT_ADDRESS, r->mac, 6) != 6) {
        kprintf("[RNDIS] %s: no MAC address\n", UsbDevName(d));
        goto fail;
    }
    RNDIS_BIND_ABORT();
    rndis_poll_media(r);                /* the medium's first word */
    if (r->media < 0) r->link = 1;      /* no answer: assume connected */

    NetAttach(&g_rndis_adapter);        /* (again on a rebind: new MAC, DHCP restarts) */
    r->attached = true;
    r->bind_state = 3;
    UsbPhaseNote("rndis-bound", UsbDevName(d));
    kprintf("[RNDIS] %s: %02x:%02x:%02x:%02x:%02x:%02x, media %s — the stack's adapter now\n",
            UsbDevName(d), r->mac[0], r->mac[1], r->mac[2], r->mac[3], r->mac[4], r->mac[5],
            rndis_media_str(r));
    rndis_log_state(r, reuse ? "rebound" : "bound");
    sched_create_thread("rndisrx", rndis_rx_thread, r, PRIO_DEVICE);
    return;

fail:
    if (gen != r->gen || UsbDevGone(d)) {   /* an abort wearing a failure's clothes */
        r->bind_state = 4;
        return;
    }
    r->dead = true;                     /* the slot stays for the next arrival */
    r->media = 1;
    r->bind_state = 4;
    UsbPhaseNote("rndis-bind-failed", UsbDevName(d));
    rndis_log_state(r, "bind failed");
#undef RNDIS_BIND_ABORT
}

/* The bind worker: pops queued arrivals one at a time and binds them.
 * Arrivals during a bind queue behind it (bindq_push in the probe);
 * nothing re-enters the bind, and a device that is already gone when
 * its turn comes is skipped without a single transfer. */
static void rndis_bind_thread(void *arg)
{
    (void)arg;
    for (;;) {
        UsbDev *d;
        UINT8 iface;
        if (!bindq_pop(&d, &iface)) {
            sched_sleep_until(NULL, sched_ticks() + 2);
            continue;
        }
        if (UsbDevGone(d)) {
            kprintf("[RNDIS] %s: bind skipped — already gone\n", UsbDevName(d));
            if (g_rndis && g_rndis->bind_state == 1) g_rndis->bind_state = 4;
            continue;
        }
        rndis_bind(d, iface);
    }
}

void *UsbRndisProbe(UsbDev *d, const UsbIface *f)
{
    /* the communications interface: RNDIS presents as wireless-controller
     * E0/01/03 (dedicated) or as a CDC control interface 02/02/FF (the
     * gadget/Android presentation, QEMU's usb-net among them) */
    bool rndis = (f->cls == 0xE0 && f->sub == 0x01 && f->proto == 0x03) ||
                 (f->cls == 0x02 && f->sub == 0x02 && f->proto == 0xFF);
    if (!rndis) return NULL;

    Rndis *r = g_rndis;
    if (r && r->usb == d && !r->dead) {
        /* This device is already claimed (a second candidate interface,
         * or its re-probe while queued/binding/bound): the one bind
         * scans the whole configuration, so there is nothing to add. */
        return r;
    }
    /* One adapter at a time — but a phone toggling tethering re-enumerates
     * (new device, new randomized MAC), and its new arrival can be probed
     * while the old binding is still on the books.  A live binding wins;
     * a dead one is rebound in place, so the adapter the stack holds is
     * the same one before and after. */
    if (r && !r->dead && r->bind_state == 3 && !UsbDevGone(r->usb)) return NULL;

    if (!r) {
        r = kzalloc(sizeof(Rndis));
        if (!r) return NULL;
        r->rxbuf = kmalloc(PIPE_BYTES);
        r->txbuf = kmalloc(RNDIS_PKT_HDR + 1518);
        if (!r->rxbuf || !r->txbuf) {
            if (r->rxbuf) kfree(r->rxbuf);
            if (r->txbuf) kfree(r->txbuf);
            kfree(r);
            return NULL;
        }
        r->media = -1;
        g_rndis = r;
    }
    /* Claim the interface and hand the device to the bind worker —
     * no transfers happen here, on the usb thread (see the queue's
     * comment at the top of this file's bind section). */
    if (!g_bind_thread_up) {
        g_bind_thread_up = true;
        sched_create_thread("rndisbind", rndis_bind_thread, NULL, PRIO_DEVICE);
    }
    if (r->bind_state != 2) r->bind_state = 1;
    UsbPhaseNote("rndis-queued", UsbDevName(d));
    if (!bindq_push(d, f->number))
        kprintf("[RNDIS] %s: bind queue full — will bind on a later arrival\n",
                UsbDevName(d));
    return r;
}
