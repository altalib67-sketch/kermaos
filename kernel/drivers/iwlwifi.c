/*
 * iwlwifi.c — Intel Wireless-AC 9560 (CNVi) — native staged bring-up
 *
 * The 9560 on the user's Acer (Jasper Lake, Celeron N4500) is a CNVi
 * part: the MAC lives in the chipset at PCI 00:14.3 (8086:4DF0) and the
 * 9560 CRF is the radio.  The host interface is Intel's classic PCIe
 * transport (CSR + FH DMA), the same one Linux iwlwifi drives; the
 * register values and sequences here follow that transport:
 *
 *   probe -> claim host ownership (CSR_HW_IF_CONFIG PCI_OWN_SET)
 *         -> APM init (chicken bits, INIT_DONE, DMA clock, L1 off)
 *         -> parse the embedded runtime firmware (TLV format)
 *         -> arm the FH receive queue (RSCSR registers)
 *         -> initialise the FH transmit side (keep-warm page, SCD
 *            FIFOs, TX DMA channels 0-7, FH chicken bits)
 *         -> release the CPU reset, push the runtime sections through
 *            the FH service channel, watch FH_UCODE_LOAD_STATUS fill in
 *         -> wait for the firmware's ALIVE notification on the RX queue
 *
 * Everything is polled with bounded timeouts — every wait sleeps or
 * hands the kernel lock over, none spins — and logged per stage, so
 * on real hardware the serial log (and `wifi status`, which carries
 * the stop reason and a register snapshot) says exactly how far the
 * card got and why it stopped.  The 802.11/mvm layer past ALIVE
 * (init commands, scan, association, WPA2) is deliberately NOT
 * stubbed with fake success: the Terminal `wifi` command reports
 * the stage reached.
 *
 * Firmware: iwlwifi-9000-pu-b0-jf-b0-46.ucode (linux-firmware, via the
 * Debian firmware-iwlwifi package), embedded in iwlwifi_fw.c under
 * Intel's redistribution licence.
 */

#include "iwlwifi.h"
#include "../include/types.h"
#include "../hal/pci.h"
#include "../ke/printf.h"
#include "../ke/scheduler.h"
#include "../ke/smp.h"
#include "../arch/x86_64/cpu.h"
#include "../arch/x86_64/apic.h"
#include "../mm/vmm.h"
#include "../lib/string.h"

extern const UINT8  iwlwifi_9560_ucode[];
extern const UINT32 iwlwifi_9560_ucode_size;

/* ---- CSR registers (offsets from BAR0) ------------------------------- */
#define CSR_HW_IF_CONFIG_REG   0x000
#define CSR_INT                0x008
#define CSR_INT_MASK           0x00C
#define CSR_FH_INT_STATUS      0x010
#define CSR_RESET              0x020
#define CSR_GP_CNTRL           0x024
#define CSR_HW_REV             0x028
#define CSR_UCODE_DRV_GP1      0x054
#define CSR_UCODE_DRV_GP1_CLR  0x05C
#define CSR_MBOX_SET_REG       0x088
#define CSR_GIO_CHICKEN_BITS   0x100
#define CSR_DBG_HPET_MEM_REG   0x240
#define CSR_DBG_LINK_PWR_MGMT  0x250

#define HW_IF_HAP_WAKE         0x00080000u
#define HW_IF_PCI_OWN_SET      0x00400000u
#define HW_IF_WAKE_ME          0x08000000u
#define GP_MAC_CLOCK_READY     0x00000001u
#define GP_INIT_DONE           0x00000004u
#define GP_MAC_ACCESS_REQ      0x00000008u
#define GP_GOING_TO_SLEEP      0x00000010u
#define GP_HW_RFKILL           0x08000000u
#define RESET_SW_RESET         0x00000080u
#define GP1_RFKILL             0x00000002u
#define GP1_CMD_BLOCKED        0x00000004u
#define GIO_L1A_NO_L0S_RX      0x00800000u
#define HPET_VAL               0xFFFF0000u
#define INT_BIT_FH_TX          (1u << 27)
#define INT_BIT_ALIVE          (1u << 0)
#define MBOX_OS_ALIVE          (1u << 5)

/* HBUS window into the peripheral (PRPH) register space */
#define HBUS_TARG_PRPH_WADDR   0x444
#define HBUS_TARG_PRPH_RADDR   0x448
#define HBUS_TARG_PRPH_WDAT    0x44C
#define HBUS_TARG_PRPH_RDAT    0x450

/* PRPH registers */
#define PRPH_APMG_CLK_EN       0x3004   /* APMG_BASE 0x3000 + 0x4 */
#define PRPH_APMG_PCIDEV_STT   0x3010
#define PRPH_APMG_RTC_INT_STT  0x301C
#define APMG_DMA_CLK_RQT       0x00000200u
#define APMG_L1_ACT_DIS        0x00000800u
#define APMG_RTC_RFKILL        0x10000000u
#define PRPH_RELEASE_CPU_RESET 0x300C
#define RELEASE_CPU_RESET_BIT  (1u << 24)
#define PRPH_WFPM_GP2          0xA030B4
#define PRPH_LMPM_CHICK        0xA01FF8   /* bit 0: extended SRAM address space */
#define PRPH_SCD_TXFACT        0xA02C10   /* SCD_BASE 0xA02C00 + 0x10 */
#define PRPH_SCD_GP_CTRL       0xA02DA8   /* SCD_BASE + 0x1A8 */
#define SCD_GP_CTRL_AUTO_ACTIVE (1u << 18)

/* ---- FH (fetch hub) DMA registers ------------------------------------ */
#define FH_RSCSR_STTS_WPTR     0x1BC0
#define FH_RSCSR_RBDCB_BASE    0x1BC4
#define FH_RSCSR_RBDCB_WPTR    0x1BC8
#define FH_RCSR_CHNL0_CONFIG   0x1C00
#define FH_RSSR_RX_STATUS      0x1C44
#define RSSR_CHNL_IDLE         0x01000000u
#define FH_SRVC_SRAM_ADDR      0x19C8   /* FH_SRVC channel 9 */
#define FH_TCSR_BASE           0x1D00   /* FH_TCSR_LOWER_BOUND */
#define FH_TFDIB_BASE          0x1900   /* FH_TFDIB_LOWER_BOUND */
#define FH_UCODE_LOAD_STATUS   0x1AF0

#define FH_TCSR_CONFIG(chnl)   (FH_TCSR_BASE + ((chnl) * 0x20))
#define FH_TCSR_CREDIT(chnl)   (FH_TCSR_BASE + ((chnl) * 0x20) + 0x4)
#define FH_TCSR_BUF_STS(chnl)  (FH_TCSR_BASE + ((chnl) * 0x20) + 0x8)
#define FH_TFDIB_CTRL0(chnl)   (FH_TFDIB_BASE + ((chnl) * 0x8))
#define FH_TFDIB_CTRL1(chnl)   (FH_TFDIB_BASE + ((chnl) * 0x8) + 0x4)
#define FH_SRVC_CHNL           9
#define TFDB_VALID             0x00000003u  /* TCSR buf sts: TFD valid */
/* The BUF_STS trigger word is more than TFDB_VALID: iwlwifi also sets
 * TB_NUM (bit 20) and TB_IDX (bit 12) — with only 0x3 written the FH
 * never considered the descriptor armed, which is why the first
 * firmware chunk on the Acer produced no FH_TX completion at all. */
#define BUF_STS_TRIGGER        ((1u << 20) | (1u << 12) | TFDB_VALID)
#define TCSR_CFG_ENABLE        0x80000000u
#define TCSR_CFG_CREDIT_DIS    0x00000000u
#define TCSR_CFG_CREDIT_EN     0x00000008u
#define TCSR_CFG_CIRQ_HOST_ENDTFD 0x00100000u
#define FH_KW_MEM_ADDR_REG     0x197C   /* keep-warm page phys >> 4 */
#define FH_TX_CHICKEN_BITS_REG 0x1E98
#define FH_TX_CHICKEN_SCD_AUTO_RETRY 0x00000002u
#define FH_TCSR_CHNL_NUM       8        /* TX DMA channels 0..7 */

/* RX config per iwl_pcie_rx_hw_init: enable | ignore-RXF-empty |
 * IRQ dest = host (bit 12) | RB size 4K (bits 16-17 = 0) | RB timeout
 * 0x10 << 4 | 256 RBDs (2^8 << 20).  This used to omit the IRQ-dest
 * bit entirely. */
#define RX_CONFIG_VAL  (0x80000000u | 0x00000004u | 0x00001000u | \
                        (8u << 20) | (0x10u << 4))
#define RX_RBD_COUNT   256
#define RX_RB_SIZE     4096
#define RX_WPTR_INIT   248        /* keep an 8-entry gap, per FH rules */

/* firmware TLV types */
#define TLV_SEC_RT             19
#define TLV_SEC_INIT           20
#define TLV_FW_VERSION         36
#define TLV_NUM_OF_CPU         27
#define SEC_CPU1_CPU2_SEP      0xFFFFCCCCu
#define SEC_PAGING_SEP         0xAAAABBBBu
#define FW_MAGIC               0x0A4C5749u   /* "\nIWL" */

typedef struct {
    UINT32 offset;               /* device SRAM address / separator */
    const UINT8 *data;
    UINT32 size;
} FwSection;

#define MAX_SECTIONS 32

typedef struct {
    volatile UINT32 *bar;
    PciDevice dev;
    int stage;
    UINT32 hw_rev;
    UINT32 fw_version;
    int num_cpus;
    FwSection rt[MAX_SECTIONS];
    int rt_count;
    /* RX queue */
    volatile UINT32 *rbd;        /* RX_RBD_COUNT entries */
    UINT64 rbd_phys;
    volatile UINT32 *rx_status;  /* 8-byte status (one page) */
    UINT64 rx_status_phys;
    UINT8 *rb[RX_RBD_COUNT];
    UINT32 rx_read;              /* next RBD to process */
    UINT16 seen_len[RX_RBD_COUNT]; /* last logged frame length per RBD */
    UINT32 fw_api;               /* from the FW_VERSION TLV (the -46 file: 46) */
    /* FH transmit side */
    UINT8 *kw;                   /* the keep-warm page */
    UINT64 kw_phys;
} Iwl;

static Iwl g_w;
/* Why stage_probe stopped, for `wifi status` (the bare stage number
 * cannot tell "no card" from "card found, BAR unmapped") */
static char g_probe_detail[128];

/* Why the bring-up stopped, and the register state at the stop.
 * `wifi status` is the only telemetry real hardware gives us (a photo
 * of the Terminal), so every stage failure records a specific reason
 * here — never a bare stage number. */
static char g_stop[160];
static UINT32 g_snap_int, g_snap_fh_int, g_snap_gp, g_snap_load, g_snap_rx;
/* v5 telemetry: the FH transmit side of the load channel at the stop —
 * its TCSR config/credit/buffer-status, the RX channel config, and the
 * load queue's TFDIB descriptor pair (the load queue's write state:
 * CTRL0/CTRL1 are where a chunk is armed).  The old BUF_STS reading of
 * 0x0bad1122 on the Acer was the device's uninitialised-register
 * poison, not a driver offset error: the offsets check out against
 * iwl-fh.h (TCSR base 0x1D00, stride 0x20, BUF_STS at +8 = 0x1E28 for
 * channel 9) — the channel had simply never been through TX init. */
static UINT32 g_snap_txcsr, g_snap_credit, g_snap_bufsts, g_snap_rcsr;
static UINT32 g_snap_tfdib0, g_snap_tfdib1;

static void wifi_snapshot(void)
{
    if (!g_w.bar) return;
    g_snap_int  = g_w.bar[0x008 / 4];            /* CSR_INT */
    g_snap_fh_int = g_w.bar[0x010 / 4];          /* CSR_FH_INT_STATUS */
    g_snap_gp   = g_w.bar[0x024 / 4];            /* CSR_GP_CNTRL */
    g_snap_load = g_w.bar[0x1AF0 / 4];           /* FH_UCODE_LOAD_STATUS */
    g_snap_rx   = g_w.rx_status ? (g_w.rx_status[0] & 0xFF) : 0;
    g_snap_txcsr  = g_w.bar[FH_TCSR_CONFIG(FH_SRVC_CHNL) / 4];
    g_snap_credit = g_w.bar[FH_TCSR_CREDIT(FH_SRVC_CHNL) / 4];
    g_snap_bufsts = g_w.bar[FH_TCSR_BUF_STS(FH_SRVC_CHNL) / 4];
    g_snap_rcsr   = g_w.bar[FH_RCSR_CHNL0_CONFIG / 4];
    g_snap_tfdib0 = g_w.bar[FH_TFDIB_CTRL0(FH_SRVC_CHNL) / 4];
    g_snap_tfdib1 = g_w.bar[FH_TFDIB_CTRL1(FH_SRVC_CHNL) / 4];
}

static void wifi_stop(const char *fmt, ...)
{
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsnprintf(g_stop, sizeof(g_stop), fmt, ap);
    __builtin_va_end(ap);
    wifi_snapshot();
    kprintf("[WIFI] bring-up stopped after stage %d (%s): %s\n", g_w.stage,
            IwlWifiStageName(), g_stop);
}

/* ---- small helpers ---------------------------------------------------- */

static void wait_ms(int ms)
{
    if (interrupts_enabled() && sched_current())
        sched_sleep_until(NULL, sched_ticks() + (UINT64)(ms + 9) / 10 + 1);
    else {
        /* No sleeping in this context (early boot): slice the delay
         * and hand the kernel lock over between slices.  No wait in
         * this driver may spin uninterruptibly — a wedged card must
         * never be able to freeze the machine. */
        for (int i = 0; i < ms; i++) {
            udelay(1000);
            bkl_relax();
        }
    }
}

static UINT32 rd(UINT32 off) { return g_w.bar[off / 4]; }
static void wr(UINT32 off, UINT32 v) { g_w.bar[off / 4] = v; }
static void setbit(UINT32 off, UINT32 bits) { wr(off, rd(off) | bits); }
static void clrbit(UINT32 off, UINT32 bits) { wr(off, rd(off) & ~bits); }

/* Poll `off` until (value & mask) == want; ~timeout_ms at 1 ms steps. */
static bool iwl_poll(UINT32 off, UINT32 mask, UINT32 want, int timeout_ms)
{
    for (int t = 0; t < timeout_ms; t++) {
        if ((rd(off) & mask) == want) return true;
        wait_ms(1);
    }
    return (rd(off) & mask) == want;
}

/* Grab MAC access for PRPH work; false if the MAC will not wake. */
static bool grab_access(void)
{
    for (int tries = 0; tries < 20; tries++) {
        setbit(CSR_GP_CNTRL, GP_MAC_ACCESS_REQ);
        for (int t = 0; t < 25; t++) {
            UINT32 gp = rd(CSR_GP_CNTRL);
            if ((gp & GP_MAC_CLOCK_READY) && !(gp & GP_GOING_TO_SLEEP))
                return true;
            wait_ms(1);
        }
        clrbit(CSR_GP_CNTRL, GP_MAC_ACCESS_REQ);
        wait_ms(2);
    }
    return false;
}
static void release_access(void) { clrbit(CSR_GP_CNTRL, GP_MAC_ACCESS_REQ); }

static UINT32 prph_rd(UINT32 addr)
{
    wr(HBUS_TARG_PRPH_RADDR, (addr & 0x000FFFFFu) | (3u << 24));
    return rd(HBUS_TARG_PRPH_RDAT);
}
static void prph_wr(UINT32 addr, UINT32 v)
{
    wr(HBUS_TARG_PRPH_WADDR, (addr & 0x000FFFFFu) | (3u << 24));
    wr(HBUS_TARG_PRPH_WDAT, v);
}

/* ---- stage 1+2: probe, ownership, APM --------------------------------- */

static const UINT16 k_cnvi_ids[] = {
    0x4DF0, /* 9560 on Jasper Lake (the user's Acer, 00:14.3) */
    0x3DF0, 0x34F0, 0x43F0, 0x06F0, 0xA0F0, 0x02F0, 0x9DF0,
};

static bool stage_probe(void)
{
    /* Vendor+device match only — deliberately NO class-code filter: the
     * Jasper Lake CNVi function (00:14.3) does not reliably report the
     * network class 0280.  0x4DF0, the user's AC 9560, heads the table. */
    if (!PciFind(0x8086, k_cnvi_ids,
                 (int)(sizeof(k_cnvi_ids) / sizeof(k_cnvi_ids[0])),
                 &g_w.dev)) {
        kprintf("[WIFI] no Intel CNVi device present (scanned for 8086:"
                "4DF0/3DF0/34F0/43F0/06F0/A0F0/02F0/9DF0)\n");
        ksnprintf(g_probe_detail, sizeof(g_probe_detail),
                  "no Intel CNVi device found");
        return false;
    }
    kprintf("[WIFI] matched Intel CNVi %02x:%02x.%u device 8086:%04x, "
            "BAR0 at 0x%llx\n",
            g_w.dev.bus, g_w.dev.dev, g_w.dev.func, g_w.dev.device,
            (unsigned long long)PciBarAddress(&g_w.dev, 0));
    PciEnableDevice(&g_w.dev);
    g_w.bar = (volatile UINT32 *)PciMapBar(&g_w.dev, 0);
    if (!g_w.bar) {
        kprintf("[WIFI] BAR0 could not be mapped — giving up\n");
        ksnprintf(g_probe_detail, sizeof(g_probe_detail),
                  "CNVi 8086:%04x found at %02x:%02x.%u but BAR0 "
                  "(0x%llx) could not be mapped",
                  g_w.dev.device, g_w.dev.bus, g_w.dev.dev, g_w.dev.func,
                  (unsigned long long)PciBarAddress(&g_w.dev, 0));
        return false;
    }
    PciClaim(&g_w.dev, "iwlwifi");
    g_w.hw_rev = rd(CSR_HW_REV);
    kprintf("[WIFI] Intel CNVi %02x:%02x.%u device %04x, HW_REV 0x%08x\n",
            g_w.dev.bus, g_w.dev.dev, g_w.dev.func, g_w.dev.device,
            g_w.hw_rev);
    g_w.stage = 1;
    return true;
}

static bool stage_prepare(void)
{
    /* Host ownership (the chipset may share the function with CSME). */
    setbit(CSR_HW_IF_CONFIG_REG, HW_IF_PCI_OWN_SET);
    if (!iwl_poll(CSR_HW_IF_CONFIG_REG, HW_IF_PCI_OWN_SET, HW_IF_PCI_OWN_SET,
              200)) {
        /* Ask the ME to wake/release, then try once more. */
        setbit(CSR_HW_IF_CONFIG_REG, HW_IF_WAKE_ME);
        if (!iwl_poll(CSR_HW_IF_CONFIG_REG, HW_IF_PCI_OWN_SET,
                  HW_IF_PCI_OWN_SET, 500)) {
            kprintf("[WIFI] host ownership not granted (HW_IF_CONFIG "
                    "0x%08x) — stopping\n", rd(CSR_HW_IF_CONFIG_REG));
            wifi_stop("host ownership not granted (HW_IF_CONFIG 0x%08x) — "
                      "the chipset ME still owns the function",
                      rd(CSR_HW_IF_CONFIG_REG));
            return false;
        }
    }
    setbit(CSR_MBOX_SET_REG, MBOX_OS_ALIVE);

    /* No interrupts: everything below is polled. */
    wr(CSR_INT, 0xFFFFFFFFu);
    wr(CSR_INT_MASK, 0);

    if (rd(CSR_GP_CNTRL) & GP_HW_RFKILL)
        kprintf("[WIFI] note: hardware RF-kill is ON (radio blocked; "
                "firmware load still attempted)\n");
    wr(CSR_UCODE_DRV_GP1_CLR, GP1_RFKILL);
    wr(CSR_UCODE_DRV_GP1_CLR, GP1_CMD_BLOCKED);

    /* APM init essentials (iwl_pcie_apm_init, 8000-family path). */
    setbit(CSR_GIO_CHICKEN_BITS, GIO_L1A_NO_L0S_RX);
    setbit(CSR_DBG_HPET_MEM_REG, HPET_VAL);
    setbit(CSR_HW_IF_CONFIG_REG, HW_IF_HAP_WAKE);

    /* INIT_DONE moves the card D0U -> D0A; wait for the clock. */
    setbit(CSR_GP_CNTRL, GP_INIT_DONE);
    if (!iwl_poll(CSR_GP_CNTRL, GP_MAC_CLOCK_READY, GP_MAC_CLOCK_READY, 100)) {
        kprintf("[WIFI] MAC clock did not stabilize (GP_CNTRL 0x%08x)\n",
                rd(CSR_GP_CNTRL));
        wifi_stop("MAC clock did not stabilize after INIT_DONE "
                  "(GP_CNTRL 0x%08x)", rd(CSR_GP_CNTRL));
        return false;
    }

    if (!grab_access()) {
        kprintf("[WIFI] could not grab MAC access for APMG setup\n");
        wifi_stop("could not grab MAC access for APMG setup "
                  "(GP_CNTRL 0x%08x)", rd(CSR_GP_CNTRL));
        return false;
    }
    prph_wr(PRPH_APMG_CLK_EN, APMG_DMA_CLK_RQT);
    wait_ms(1);
    prph_wr(PRPH_APMG_PCIDEV_STT,
            prph_rd(PRPH_APMG_PCIDEV_STT) | APMG_L1_ACT_DIS);
    prph_wr(PRPH_APMG_RTC_INT_STT, APMG_RTC_RFKILL);
    release_access();

    kprintf("[WIFI] prepared: ownership + APM done (GP_CNTRL 0x%08x)\n",
            rd(CSR_GP_CNTRL));
    g_w.stage = 2;
    return true;
}

/* ---- stage 3: firmware parse ------------------------------------------ */

static UINT32 le32(const UINT8 *p)
{
    return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) |
           ((UINT32)p[3] << 24);
}

static bool stage_parse_fw(void)
{
    const UINT8 *fw = iwlwifi_9560_ucode;
    UINT32 size = iwlwifi_9560_ucode_size;

    if (size < 88 || le32(fw + 0) != 0 || le32(fw + 4) != FW_MAGIC) {
        kprintf("[WIFI] embedded firmware header invalid\n");
        wifi_stop("embedded firmware header invalid");
        return false;
    }
    /* u32 ver at offset 72 of the TLV ucode header */
    g_w.fw_version = le32(fw + 72);
    g_w.num_cpus = 2;

    UINT32 off = 88;
    int sec_init = 0;
    while (off + 8 <= size) {
        UINT32 type = le32(fw + off);
        UINT32 len = le32(fw + off + 4);
        const UINT8 *data = fw + off + 8;
        if (off + 8 + len > size) {
            kprintf("[WIFI] firmware TLV overrun at %u\n", off);
            wifi_stop("firmware TLV overrun at offset %u", off);
            return false;
        }
        if (type == TLV_FW_VERSION) {
            /* The header's ver word is a plain number here; the
             * FW_VERSION TLV's first word is the API (46). */
            if (len >= 4) g_w.fw_api = le32(data);
        } else if (type == TLV_SEC_RT) {
            if (g_w.rt_count < MAX_SECTIONS && len >= 4) {
                FwSection *s = &g_w.rt[g_w.rt_count++];
                s->offset = le32(data);
                s->data = data + 4;
                s->size = len - 4;
            }
        } else if (type == TLV_SEC_INIT) {
            sec_init++;
        } else if (type == TLV_NUM_OF_CPU && len >= 4) {
            g_w.num_cpus = (int)le32(data);
            if (g_w.num_cpus < 1 || g_w.num_cpus > 2) g_w.num_cpus = 2;
        }
        off += 8 + ((len + 3) & ~3u);
    }
    if (!g_w.rt_count) {
        kprintf("[WIFI] firmware has no runtime sections\n");
        wifi_stop("firmware has no runtime sections");
        return false;
    }
    if (!g_w.fw_api) g_w.fw_api = g_w.fw_version & 0xFF;
    kprintf("[WIFI] firmware API %u (ver 0x%08x), %d runtime sections, "
            "%d CPUs, %d init sections\n",
            g_w.fw_api, g_w.fw_version, g_w.rt_count,
            g_w.num_cpus, sec_init);
    for (int i = 0; i < g_w.rt_count; i++)
        kprintf("[WIFI]   RT section %d: SRAM 0x%08x, %u bytes%s\n", i,
                g_w.rt[i].offset, g_w.rt[i].size,
                g_w.rt[i].offset == SEC_CPU1_CPU2_SEP
                    ? " (CPU1/CPU2 separator)"
                    : g_w.rt[i].offset == SEC_PAGING_SEP
                          ? " (paging separator)"
                          : "");
    g_w.stage = 3;
    return true;
}

/* ---- stage 4: FH receive queue ---------------------------------------- */

static void *alloc_dma_pages(UINT32 pages, UINT64 *phys)
{
    void *va = kernel_alloc_pages(pages);
    if (va) {
        memset(va, 0, (UINT64)pages * 4096);
        if (phys) *phys = (UINT64)VIRT_TO_PHYS(va);
    }
    return va;
}

static bool stage_rx_init(void)
{
    /* Stop RX DMA and wait for the channel to idle. */
    wr(FH_RCSR_CHNL0_CONFIG, 0);
    if (!iwl_poll(FH_RSSR_RX_STATUS, RSSR_CHNL_IDLE, RSSR_CHNL_IDLE, 100)) {
        kprintf("[WIFI] RX channel did not idle (RSSR_RX_STATUS 0x%08x)\n",
                rd(FH_RSSR_RX_STATUS));
        wifi_stop("RX channel did not idle (RSSR_RX_STATUS 0x%08x)",
                  rd(FH_RSSR_RX_STATUS));
        return false;
    }

    g_w.rbd = (volatile UINT32 *)alloc_dma_pages(1, &g_w.rbd_phys);
    g_w.rx_status =
        (volatile UINT32 *)alloc_dma_pages(1, &g_w.rx_status_phys);
    if (!g_w.rbd || !g_w.rx_status) {
        kprintf("[WIFI] RX queue allocation failed\n");
        wifi_stop("RX queue allocation failed");
        return false;
    }
    for (int i = 0; i < RX_RBD_COUNT; i++) {
        UINT64 pa = 0;
        g_w.rb[i] = (UINT8 *)alloc_dma_pages(1, &pa);
        if (!g_w.rb[i]) {
            kprintf("[WIFI] RX buffer %d allocation failed\n", i);
            wifi_stop("RX buffer %d allocation failed", i);
            return false;
        }
        g_w.rbd[i] = (UINT32)(pa >> 8);   /* RBD holds phys [35:8] */
    }
    g_w.rx_read = 0;

    wr(FH_RSCSR_STTS_WPTR, (UINT32)(g_w.rx_status_phys >> 4));
    wr(FH_RSCSR_RBDCB_BASE, (UINT32)(g_w.rbd_phys >> 8));
    wr(FH_RSCSR_RBDCB_WPTR, RX_WPTR_INIT);
    wr(FH_RCSR_CHNL0_CONFIG, RX_CONFIG_VAL);

    kprintf("[WIFI] RX queue armed: %d buffers of %d bytes, status at "
            "0x%llx\n", RX_RBD_COUNT, RX_RB_SIZE, g_w.rx_status_phys);
    g_w.stage = 4;
    return true;
}

/* ---- stage 4.5: FH transmit init --------------------------------------- */

/* The transmit half of iwl_pcie_nic_init (iwl_pcie_tx_init +
 * iwl_trans_pcie_tx_start), reduced to what the FH needs before ANY
 * channel — the service channel 9 included — will move a byte.  None
 * of this existed before v5: no keep-warm page was ever programmed,
 * the SCD FIFOs were never activated and no TX DMA channel was ever
 * enabled, so the FH sat idle no matter how the load channel itself
 * was armed. */
static bool stage_fh_tx_init(void)
{
    g_w.kw = (UINT8 *)alloc_dma_pages(1, &g_w.kw_phys);
    if (!g_w.kw) {
        wifi_stop("no DMA memory for the FH keep-warm page");
        return false;
    }
    if (!grab_access()) {
        wifi_stop("could not grab MAC access for FH TX init "
                  "(GP_CNTRL 0x%08x)", rd(CSR_GP_CNTRL));
        return false;
    }
    prph_wr(PRPH_SCD_TXFACT, 0);                       /* FIFOs off while setting up */
    prph_wr(PRPH_SCD_GP_CTRL,
            prph_rd(PRPH_SCD_GP_CTRL) | SCD_GP_CTRL_AUTO_ACTIVE);
    release_access();

    wr(FH_KW_MEM_ADDR_REG, (UINT32)(g_w.kw_phys >> 4));
    for (int chan = 0; chan < FH_TCSR_CHNL_NUM; chan++)
        wr(FH_TCSR_CONFIG(chan), TCSR_CFG_ENABLE | TCSR_CFG_CREDIT_EN);
    setbit(FH_TX_CHICKEN_BITS_REG, FH_TX_CHICKEN_SCD_AUTO_RETRY);

    if (!grab_access()) {
        wifi_stop("could not grab MAC access to activate the SCD FIFOs "
                  "(GP_CNTRL 0x%08x)", rd(CSR_GP_CNTRL));
        return false;
    }
    prph_wr(PRPH_SCD_TXFACT, 0xFF);                    /* activate all TX FIFOs */
    release_access();

    kprintf("[WIFI] FH TX init: keep-warm at 0x%llx, channels 0-%d "
            "enabled, chicken 0x%08x, SCD_TXFACT on\n",
            (unsigned long long)g_w.kw_phys, FH_TCSR_CHNL_NUM - 1,
            rd(FH_TX_CHICKEN_BITS_REG));
    return true;
}

/* ---- stage 5: firmware load over the FH service channel ---------------- */

/* One chunk: host buffer -> device SRAM via FH channel 9.
 * Mirrors iwl_pcie_load_firmware_chunk(_fh) exactly:
 *   - the register programming happens under a NIC-access grab;
 *   - TFDIB CTRL1 = (physical[35:32] << 28) | byte_cnt, the count in
 *     BYTES in the low bits.  The old encoding — address bits in the
 *     low half and (len/4) << 8 — told the FH to move 44,544 bytes
 *     for the 696-byte first chunk, from a nonsense address;
 *   - BUF_STS gets TB_NUM|TB_IDX|TFDB_VALID (0x101003), not just 0x3;
 *   - a destination inside [0x40000, 0x57FFF] is the extended SRAM
 *     window: LMPM_CHICK bit 0 is set for the transfer and the FULL
 *     address is passed (the old code subtracted 0x40000 instead). */
static bool fh_load_chunk(UINT32 dst, const UINT8 *src, UINT32 len)
{
    UINT64 pa = 0;
    UINT32 pages = (len + 4095) / 4096;
    UINT8 *bounce = (UINT8 *)alloc_dma_pages(pages, &pa);
    if (!bounce) {
        wifi_stop("no DMA memory for the FH chunk to SRAM 0x%08x "
                  "(%u bytes)", dst, len);
        return false;
    }
    memcpy(bounce, src, len);
    bool extended = dst >= 0x40000 && dst <= 0x57FFF;

    if (!grab_access()) {
        kernel_free_pages(bounce, pages);
        wifi_stop("no MAC access to arm the FH chunk to SRAM 0x%08x",
                  dst);
        return false;
    }
    if (extended)
        prph_wr(PRPH_LMPM_CHICK, prph_rd(PRPH_LMPM_CHICK) | 1u);

    /* Pause the service channel, point it at the SRAM destination. */
    wr(FH_TCSR_CONFIG(FH_SRVC_CHNL), 0);
    wr(FH_SRVC_SRAM_ADDR, dst);

    wr(FH_TFDIB_CTRL0(FH_SRVC_CHNL), (UINT32)(pa & 0xFFFFFFFFu));
    wr(FH_TFDIB_CTRL1(FH_SRVC_CHNL),
       (UINT32)(((pa >> 32) & 0xFu) << 28) | len);
    wr(FH_TCSR_BUF_STS(FH_SRVC_CHNL), BUF_STS_TRIGGER);
    wr(FH_TCSR_CONFIG(FH_SRVC_CHNL),
       TCSR_CFG_ENABLE | TCSR_CFG_CREDIT_DIS | TCSR_CFG_CIRQ_HOST_ENDTFD);
    release_access();

    /* Completion: the FH TX interrupt bit latches in CSR_INT. */
    bool ok = false;
    for (int t = 0; t < 2000; t++) {
        if (rd(CSR_INT) & INT_BIT_FH_TX) {
            wr(CSR_INT, INT_BIT_FH_TX);
            ok = true;
            break;
        }
        if ((rd(FH_TCSR_BUF_STS(FH_SRVC_CHNL)) & TFDB_VALID) == 0) {
            ok = true;
            break;
        }
        wait_ms(1);
    }
    wr(FH_TCSR_CONFIG(FH_SRVC_CHNL), 0);
    if (extended && grab_access()) {
        prph_wr(PRPH_LMPM_CHICK, prph_rd(PRPH_LMPM_CHICK) & ~1u);
        release_access();
    }
    kernel_free_pages(bounce, pages);
    if (!ok) {
        kprintf("[WIFI] FH chunk to 0x%08x (%u bytes) timed out "
                "(CSR_INT 0x%08x, FH_INT 0x%08x)\n",
                dst, len, rd(CSR_INT), rd(CSR_FH_INT_STATUS));
        wifi_stop("FH chunk to SRAM 0x%08x (%u bytes) timed out — no FH_TX "
                  "completion (CSR_INT 0x%08x, FH_INT 0x%08x, BUF_STS 0x%08x)",
                  dst, len, rd(CSR_INT), rd(CSR_FH_INT_STATUS),
                  rd(FH_TCSR_BUF_STS(FH_SRVC_CHNL)));
    }
    return ok;
}

static bool fh_load_section(const FwSection *s)
{
    UINT32 done = 0;
    while (done < s->size) {
        UINT32 n = s->size - done;
        if (n > 0x20000) n = 0x20000;   /* FH_MEM_TB_MAX_LENGTH */
        if (!fh_load_chunk(s->offset + done, s->data + done, n))
            return false;
        done += n;
    }
    return true;
}

/* Load one CPU's sections (from `from` until a separator or the end),
 * mirroring iwl_pcie_load_cpu_sections_8000: per-section load-status
 * bits accumulate, then the CPU's half of FH_UCODE_LOAD_STATUS is set
 * to all-ones.  Returns the index loading stopped at. */
static int load_cpu_sections(int cpu, int from)
{
    UINT32 status = rd(FH_UCODE_LOAD_STATUS);
    UINT32 sec_num = (cpu == 1) ? 1u : 0x10000u;
    int i = from;
    for (; i < g_w.rt_count; i++) {
        const FwSection *s = &g_w.rt[i];
        if (s->offset == SEC_CPU1_CPU2_SEP ||
            s->offset == SEC_PAGING_SEP) {
            i++;
            break;
        }
        if (!fh_load_section(s)) {
            kprintf("[WIFI] section %d (SRAM 0x%08x) failed to load\n",
                    i, s->offset);
            if (!g_stop[0])
                wifi_stop("section %d (SRAM 0x%08x, %u bytes) failed to load",
                          i, s->offset, s->size);
            return -1;
        }
        status |= sec_num;
        wr(FH_UCODE_LOAD_STATUS, status);
        sec_num = (cpu == 1) ? ((sec_num << 1) | 1u)
                             : ((sec_num << 1) | 0x10000u);
    }
    wr(FH_UCODE_LOAD_STATUS, cpu == 1 ? 0xFFFFu : 0xFFFFFFFFu);
    return i;
}

static bool stage_load_fw(void)
{
    /* iwl_pcie_load_given_ucode_8000's order: the WFPM debug marker,
     * then the CPU reset is RELEASED FIRST ("configure the ucode to
     * be ready to get the secured image"), and only then are the
     * sections pushed.  This stage used to load with the CPUs still
     * held in reset and release afterwards — the opposite of the
     * reference sequence. */
    if (!grab_access()) {
        kprintf("[WIFI] load: no MAC access to release the CPU reset\n");
        wifi_stop("no MAC access to release the CPU reset before the "
                  "firmware load (GP_CNTRL 0x%08x)", rd(CSR_GP_CNTRL));
        return false;
    }
    prph_wr(PRPH_WFPM_GP2, 0x01010101);            /* debug marker */
    prph_wr(PRPH_RELEASE_CPU_RESET, RELEASE_CPU_RESET_BIT);
    release_access();

    int next = load_cpu_sections(1, 0);
    if (next < 0) return false;
    if (g_w.num_cpus > 1 && next < g_w.rt_count) {
        if (load_cpu_sections(2, next) < 0) return false;
    }

    kprintf("[WIFI] firmware loaded, CPU reset released: "
            "FH_UCODE_LOAD_STATUS 0x%08x\n", rd(FH_UCODE_LOAD_STATUS));
    g_w.stage = 5;
    return true;
}

/* ---- stage 6: ALIVE ----------------------------------------------------- */

/* Scan the RX buffers for the ALIVE notification.  An FH receive
 * buffer holds an iwl_rx_packet: a u32 len_n_flags (frame length in
 * the low 14 bits) followed by the command header, whose first byte
 * is the opcode — at offset 4, not 0.  (This stage used to read the
 * opcode from the length word itself, so it could never have matched
 * an ALIVE even if one had arrived.)  ALIVE = 1 (REPLY_ALIVE), the
 * first notification the runtime firmware sends.  Every buffer is
 * scanned directly rather than trusting one reading of the status
 * word's closed-RBD index; each new frame is logged once. */
static bool stage_wait_alive(void)
{
    int last_opcode = -1;
    for (int t = 0; t < 10000; t += 5) {
        for (int i = 0; i < RX_RBD_COUNT; i++) {
            const UINT8 *rb = g_w.rb[i];
            UINT32 w0 = le32(rb);
            UINT32 len = w0 & 0x3FFF;
            if (len < 8 || len > RX_RB_SIZE) continue;
            if (g_w.seen_len[i] == (UINT16)len) continue;
            g_w.seen_len[i] = (UINT16)len;
            UINT8 opcode = rb[4];
            last_opcode = opcode;
            kprintf("[WIFI] RX notification in buffer %d: opcode 0x%02x, "
                    "%u bytes\n", i, opcode, len);
            if (opcode == 0x01) {
                kprintf("[WIFI] *** ALIVE: firmware is running "
                        "(alive data words 0x%08x 0x%08x 0x%08x) ***\n",
                        le32(rb + 8), le32(rb + 12), le32(rb + 16));
                g_w.stage = 6;
                return true;
            }
        }
        if (rd(CSR_INT) & INT_BIT_ALIVE) wr(CSR_INT, INT_BIT_ALIVE);
        wait_ms(5);
    }
    kprintf("[WIFI] no ALIVE within 10 s (rx closed index %u, CSR_INT "
            "0x%08x, GP_CNTRL 0x%08x) — firmware did not start\n",
            g_w.rx_status[0] & 0xFF, rd(CSR_INT), rd(CSR_GP_CNTRL));
    if (last_opcode >= 0)
        wifi_stop("firmware answered but sent no ALIVE in 10 s (last "
                  "notification opcode 0x%02x, rx closed index %u)",
                  last_opcode, g_w.rx_status[0] & 0xFF);
    else
        wifi_stop("no ALIVE within 10 s — the firmware sent nothing at "
                  "all (rx closed index %u, CSR_INT 0x%08x, GP_CNTRL "
                  "0x%08x)", g_w.rx_status[0] & 0xFF, rd(CSR_INT),
                  rd(CSR_GP_CNTRL));
    return false;
}

/* ---- entry point + public API ------------------------------------------- */

void IwlWifiInit(void)
{
    memset(&g_w, 0, sizeof(g_w));
    if (!stage_probe()) return;
    if (!stage_prepare()) return;
    if (!stage_parse_fw()) return;
    if (!stage_rx_init()) return;
    if (!stage_fh_tx_init()) return;
    if (!stage_load_fw()) return;
    stage_wait_alive();
    kprintf("[WIFI] bring-up finished at stage %d (%s)\n", g_w.stage,
            IwlWifiStageName());
}

int IwlWifiStage(void) { return g_w.stage; }

const char *IwlWifiStageName(void)
{
    static const char *names[] = {
        "absent", "probed", "prepared", "fw-parsed",
        "rx-ready", "fw-loaded", "alive",
    };
    if (g_w.stage < 0 || g_w.stage > 6) return "unknown";
    return names[g_w.stage];
}

void IwlWifiStatus(char *buf, UINT32 cap)
{
    if (!buf || !cap) return;
    if (g_w.stage == 0) {
        if (g_probe_detail[0]) {
            ksnprintf(buf, cap, "Wi-Fi: %s", g_probe_detail);
            buf[cap - 1] = 0;
            return;
        }
        strncpy(buf, "Wi-Fi: no Intel CNVi device found", cap - 1);
        return;
    }
    char tmp[512];
    if (g_w.stage >= 6) {
        ksnprintf(tmp, sizeof(tmp),
                  "Wi-Fi 9560: stage 6 (alive), fw API %u, HW_REV 0x%x — "
                  "firmware is running; scan/connect not implemented yet",
                  g_w.fw_api, g_w.hw_rev);
    } else if (g_stop[0]) {
        /* The reason is the point of the exercise; the snapshot rides
         * along as far as the caller's buffer lets it.  v5 adds the
         * load channel's TCSR config/credit, the RX channel config
         * and the TFDIB descriptor pair (the load queue's write
         * state) to the original INT/FH/GP/LOAD set. */
        ksnprintf(tmp, sizeof(tmp),
                  "Wi-Fi 9560: stage %d (%s) — stopped: %s "
                  "[INT 0x%x FH 0x%x GP 0x%x LOAD 0x%x rx %u "
                  "TXCSR9 0x%x CREDIT9 0x%x BUFSTS 0x%x RCSR 0x%x "
                  "TFDIB 0x%x/0x%x]",
                  g_w.stage, IwlWifiStageName(), g_stop,
                  g_snap_int, g_snap_fh_int, g_snap_gp, g_snap_load,
                  g_snap_rx, g_snap_txcsr, g_snap_credit, g_snap_bufsts,
                  g_snap_rcsr, g_snap_tfdib0, g_snap_tfdib1);
    } else {
        ksnprintf(tmp, sizeof(tmp),
                  "Wi-Fi 9560: stage %d (%s), fw API %u, HW_REV 0x%x",
                  g_w.stage, IwlWifiStageName(), g_w.fw_api, g_w.hw_rev);
    }
    strncpy(buf, tmp, cap - 1);
    buf[cap - 1] = 0;
}

bool IwlWifiScan(void)
{
    kprintf("[WIFI] scan requested — the 802.11 layer past ALIVE is not "
            "implemented (driver is at stage %d: %s)\n",
            g_w.stage, IwlWifiStageName());
    return false;
}

bool IwlWifiConnect(const char *ssid, const char *key)
{
    (void)key;
    kprintf("[WIFI] connect to \"%s\" requested — association/WPA2 are "
            "not implemented yet (driver is at stage %d: %s)\n",
            ssid ? ssid : "?", g_w.stage, IwlWifiStageName());
    return false;
}
