/*
 * main.c — KiSystemStartup: the C-level kernel entry point
 *
 * Initialization order:
 *
 *  Phase 1 — Boot & Foundation
 *   1. Serial port  — must be first; gives us debug output from the start
 *   2. Framebuffer  — early visual output
 *   3. PMM          — physical memory manager (reads the memory map)
 *   4. Paging       — takes ownership of page tables from bootloader;
 *                     enables NX; PHYSMAP must be live before this
 *   5. VMM          — kernel heap (depends on PMM + paging)
 *   6. GDT          — reload segments; set up TSS/IST stacks
 *   7. IDT          — exception/interrupt handlers
 *   8. APIC         — disable legacy PIC; enable APIC timer
 *   9. Scheduler    — create idle thread; ready for preemption
 *
 *  Phase 2 — NT Kernel Personality
 *  10. Object Manager  (ObInitialize)
 *  11. Security SRM    (SeInitialize + SeCreateSystemToken)
 *  12. Process Manager (PsInitialize)
 *  13. Registry        (CmInitialize)
 *  14. Syscall dispatcher (SyscallInitialize — INT 0x2E + SYSCALL MSR)
 *
 *  Phase 3 — I/O, Section Objects, PE Loader
 *  15. I/O Manager      (IoInitialize)
 *  16. Section Objects  (MmInitializeSections)
 *  17. PE32+ Loader     (LdrInitialize)
 *
 *  Phase 4 — File System
 *  18. VFS Layer        (VfsInitialize)
 *  19. InitRD driver    (InitrdMount)
 *
 *  Phase 5 — Process Isolation & User-Mode Foundation
 *  20. KPCR             (KiInitializeKpcr — GS base for per-CPU state)
 *
 *  Enable IRQs, create test threads, enter idle loop.
 */

#include "../fs/persist.h"
#include "../fs/drives.h"
#include "../include/types.h"
#include "../../include/boot_protocol.h"
#include "../hal/serial.h"
#include "../hal/framebuffer.h"
#include "../hal/display.h"
#include "../mm/pmm.h"
#include "../mm/vmm.h"
#include "../arch/x86_64/gdt.h"
#include "../arch/x86_64/idt.h"
#include "../arch/x86_64/apic.h"
#include "../arch/x86_64/paging.h"
#include "../arch/x86_64/cpu.h"
#include "printf.h"
#include "scheduler.h"
#include "idle.h"
#include "kpcr.h"
#include "smp.h"
#include "../lib/string.h"
#include "syscall.h"
#include "../ob/ob.h"
#include "../ps/ps.h"
#include "../cm/cm.h"
#include "../se/se.h"
#include "../io/io.h"
#include "../io/pnp.h"
#include "../mm/vma.h"
#include "../mm/section.h"
#include "../ldr/ldr.h"
#include "../ldr/user_stubs.h"
#include "probe.h"
#include "../fs/vfs.h"
#include "../fs/initrd.h"
#include "../fs/update.h"
#include "../fs/recovery.h"
#include "../fs/reset.h"
#include "../fs/setup.h"
#include "../fs/bootfiles.h"
#include "../fs/ramfs.h"
#include "../hal/pci.h"
#include "../hal/firmware.h"
#include "../hal/efi.h"
#include "../drivers/usb.h"
#include "../drivers/iwlwifi.h"
#include "../drivers/i2chid.h"
#include "../drivers/vmbus.h"
#include "../hal/acpi.h"
#include "../hal/aml.h"
#include "../hal/ioapic.h"
#include "../hal/hpet.h"
#include "../net/net.h"
#include "../net/wfp.h"
#include "../um/um.h"
#include "version.h"
#include "../ps/csrss.h"
#include "../gdi/gdi.h"
#include "../wm/wm.h"
#include "../wm/desktop.h"
#include "../wm/input.h"
#include "../hal/ps2.h"
#include "../drivers/audio.h"

/* -----------------------------------------------------------------------
 * Banner
 * ----------------------------------------------------------------------- */
static void print_banner(void)
{
    fb_set_colors(FB_YELLOW, FB_BOOT_BG);
    kprintf("\n");
    kprintf("  ██╗  ██╗  █████╗  ███╗   ██╗ ██████╗   █████╗  ██╗  ██╗  █████╗ \n");
    kprintf("  ██║ ██╔╝ ██╔══██╗ ████╗  ██║ ██╔══██╗ ██╔══██╗ ██║ ██╔╝ ██╔══██╗\n");
    kprintf("  █████╔╝  ███████║ ██╔██╗ ██║ ██║  ██║ ███████║ █████╔╝  ███████║\n");
    kprintf("  ██╔═██╗  ██╔══██║ ██║╚██╗██║ ██║  ██║ ██╔══██║ ██╔═██╗  ██╔══██║\n");
    kprintf("  ██║  ██╗ ██║  ██║ ██║ ╚████║ ██████╔╝ ██║  ██║ ██║  ██╗ ██║  ██║\n");
    kprintf("  ╚═╝  ╚═╝ ╚═╝  ╚═╝ ╚═╝  ╚═══╝ ╚═════╝  ╚═╝  ╚═╝ ╚═╝  ╚═╝ ╚═╝  ╚═╝\n");
    kprintf("\n");
    fb_set_colors(FB_BOOT_FG, FB_BOOT_BG);
    kprintf("  Windows-compatible OS kernel  [version %s]\n", NovaVersion());
    kprintf("  Built: " __DATE__ " " __TIME__ "\n");
    kprintf("\n");
}

/* -----------------------------------------------------------------------
 * Demo threads — smoke tests
 * ----------------------------------------------------------------------- */
/* The keyboard and mouse polls (PS/2 and USB HID), once per 10 ms tick.
 * They used to run in the timer interrupt, but their port and MMIO reads
 * can block for milliseconds under emulation (QEMU serializes device
 * access), which with interrupts off delayed every Sleep and wait timeout
 * due on that CPU meanwhile (sleeptest timer: 1 to 3 ms late at the 95th
 * percentile under load, instead of 0.3 ms).  A thread woken by its TSC
 * deadline goes to the front of its run queue, so the polls still run as
 * soon as the tick comes, just with interrupts enabled. */
static void device_poll_thread(void *arg)
{
    (void)arg;
    bkl_release();                        /* (they never needed the kernel lock) */
    for (;;) {
        sched_sleep_until_tsc(NULL, sched_tick_tsc(sched_ticks() + 1));
        ps2_poll();
        UsbPoll();
    }
}

static void thread_a(void *arg)
{
    (void)arg;
    for (int i = 0; i < 5; i++) {
        kprintf("[Thread A] iteration %d (TID=%lu)\n",
                i, sched_current()->tid);
        sched_yield();
    }
    kprintf("[Thread A] done\n");
}

static void thread_b(void *arg)
{
    (void)arg;
    for (int i = 0; i < 5; i++) {
        kprintf("[Thread B] iteration %d (TID=%lu)\n",
                i, sched_current()->tid);
        sched_yield();
    }
    kprintf("[Thread B] done\n");
}

static void memory_test_thread(void *arg)
{
    (void)arg;
    kprintf("[MemTest] Testing kernel heap...\n");

    void *ptrs[16];
    static const size_t sizes[] = { 8, 16, 32, 64, 128, 256, 512, 1024,
                                    2048, 4096, 8192, 16384,
                                    32, 64, 128, 256 };
    for (int i = 0; i < 16; i++) {
        ptrs[i] = kmalloc(sizes[i]);
        if (ptrs[i]) {
            __builtin_memset(ptrs[i], (int)(0xAA + i), sizes[i]);
        } else {
            kprintf("[MemTest] FAIL: kmalloc(%zu) returned NULL\n", sizes[i]);
        }
    }

    bool ok = true;
    for (int i = 0; i < 16; i++) {
        if (!ptrs[i]) continue;
        uint8_t *p = ptrs[i];
        for (size_t j = 0; j < sizes[i]; j++) {
            if (p[j] != (uint8_t)(0xAA + i)) {
                kprintf("[MemTest] FAIL: corruption at ptrs[%d][%zu]\n", i, j);
                ok = false;
                break;
            }
        }
    }

    for (int i = 0; i < 16; i++) {
        if (ptrs[i]) kfree(ptrs[i]);
    }

    if (ok) kprintf("[MemTest] All allocations OK\n");

    uint64_t total, free_pages, used;
    pmm_stats(&total, &free_pages, &used);
    kprintf("[MemTest] PMM: %lu MiB total, %lu MiB free, %lu MiB used\n",
            (total * PAGE_SIZE) >> 20,
            (free_pages * PAGE_SIZE) >> 20,
            (used  * PAGE_SIZE) >> 20);
}

/* -----------------------------------------------------------------------
 * KiSystemStartup — C kernel entry
 * @info_phys: physical address of BootInfo (use physmap to access)
 * ----------------------------------------------------------------------- */
void __attribute__((noreturn)) KiSystemStartup(const BootInfo *info_phys)
{
    /* ------------------------------------------------------------------
     * STEP 1: Serial port
     * ------------------------------------------------------------------ */
    serial_init(SERIAL_COM1_BASE);
    early_printf("\r\n[Kandaka] Serial console active\r\n");
    early_printf("[Kandaka] Kernel entry at %p\r\n", (void *)KiSystemStartup);

    const BootInfo *info = (const BootInfo *)(PHYSMAP_BASE + (uintptr_t)info_phys);

    if (info->magic != BOOT_MAGIC) {
        early_printf("[Kandaka] FATAL: Bad boot magic 0x%016llx\r\n",
                     (unsigned long long)info->magic);
        for (;;) { cli(); hlt(); }
    }

    early_printf("[Kandaka] Boot protocol v%u\r\n", info->version);

    /* ------------------------------------------------------------------
     * STEP 2: Framebuffer
     * ------------------------------------------------------------------ */
    fb_init(&info->framebuffer);
    static BootFramebuffer boot_fb;       /* for the display driver, after the boot data is reused */
    boot_fb = info->framebuffer;
    print_banner();

    /* Quiet boot (v2): from here on the log goes to the serial port and
     * the in-memory boot log (written to \EFI\KANDAKA\bootlog.txt on the
     * installation stick) only.  Rendering every line on the framebuffer
     * console cost ~23 minutes of the v1 boot on the Acer; the banner
     * above is the last thing the boot prints on screen.  A panic or a
     * failed assertion re-enables framebuffer output (printf.h), and the
     * desktop turns it off for good once it owns the screen. */
    kprintf_set_fb_enabled(false);

    /* ------------------------------------------------------------------
     * STEP 3-5: Memory (PMM, Paging, VMM)
     * ------------------------------------------------------------------ */
    kprintf("=== Phase 1: Memory Manager ===\n");
    pmm_init(info);
    FirmwareBootInfo(info);               /* the bootloader's SMBIOS copy */
    EfiBootInfo(info);                    /* the firmware's runtime services (variables) */
    smp_early(info);                      /* before the memory map can be reused */
    UINT64 rsdp = info->rsdp_physical;    /* for AcpiInitialize, once paging is up */
    SetupBootInfo(info);                  /* installation media (booted from the disc) */
    BootFilesInfo(info);                  /* the files beside the kernel (\EFI\NOVA\Files) */
    UpdateBootInfo(info);                 /* an update's first start, or one that failed */
    RecoveryBootInfo(info);               /* safe mode, startup repair (Advanced startup) */

    kprintf("=== Phase 1: Paging ===\n");
    paging_init();

    kprintf("=== Phase 1: VMM / Heap ===\n");
    vmm_init();

    /* ------------------------------------------------------------------
     * STEP 6-8: GDT, IDT, APIC
     * ------------------------------------------------------------------ */
    kprintf("=== Phase 1: GDT ===\n");
    gdt_init();

    /* This CPU's KPCR (GS points at it from here on in kernel mode), and
     * the big kernel lock, which kernel code holds while it runs (smp.h) */
    KiInitializeKpcr(&g_kpcr[0], 0);
    g_kpcr[0].Gdt    = gdt_boot();
    g_kpcr[0].Tss    = &gdt_boot()->tss;
    g_kpcr[0].Online = 1;
    vmm_percpu_ready();

    kprintf("=== Phase 1: IDT ===\n");
    idt_init();

    kprintf("=== Phase 1: APIC ===\n");
    HpetInit(rsdp);                       /* the reference clock for calibrating the timers */
    apic_init();

    /* ------------------------------------------------------------------
     * STEP 9: Scheduler
     * ------------------------------------------------------------------ */
    kprintf("=== Phase 1: Scheduler ===\n");
    sched_init();
    bkl_acquire_boot();                   /* boot runs under the big kernel lock */

    /* ------------------------------------------------------------------
     * STEP 10: Object Manager
     * ------------------------------------------------------------------ */
    kprintf("=== Phase 2: Object Manager ===\n");
    ObInitialize();

    /* ------------------------------------------------------------------
     * STEP 11: Security Reference Monitor
     * ------------------------------------------------------------------ */
    kprintf("=== Phase 2: Security Reference Monitor ===\n");
    SeInitialize();

    /* ------------------------------------------------------------------
     * STEP 12: Process Manager
     * ------------------------------------------------------------------ */
    kprintf("=== Phase 2: Process Manager ===\n");
    PsInitialize();

    {
        PTOKEN system_token = NULL;
        if (NT_SUCCESS(SeCreateSystemToken(&system_token))) {
            PsInitialSystemProcess->Token = system_token;
            kprintf("[PS] System token assigned\n");
        }
    }

    /* ------------------------------------------------------------------
     * STEP 13: Configuration Manager (Registry)
     * ------------------------------------------------------------------ */
    kprintf("=== Phase 2: Configuration Manager ===\n");
    CmInitialize();

    /* ------------------------------------------------------------------
     * STEP 14: Syscall dispatcher (INT 0x2E + SYSCALL MSR)
     * ------------------------------------------------------------------ */
    kprintf("=== Phase 2: Syscall Dispatcher ===\n");
    SyscallInitialize();

    /* ------------------------------------------------------------------
     * STEP 15: I/O Manager
     * ------------------------------------------------------------------ */
    kprintf("=== Phase 3: I/O Manager ===\n");
    IoInitialize();

    /* ------------------------------------------------------------------
     * STEP 16: Section object subsystem
     * ------------------------------------------------------------------ */
    kprintf("=== Phase 3: Section Objects ===\n");
    MmInitializeSections();

    /* ------------------------------------------------------------------
     * STEP 17: PE32+ Loader
     * ------------------------------------------------------------------ */
    kprintf("=== Phase 3: PE Loader ===\n");
    LdrInitialize();

    /* ------------------------------------------------------------------
     * STEP 17b (Phase 6): User-mode SYSCALL stub pages
     * Allocate one physical page per stub DLL and emit x86-64 SYSCALL
     * thunk machine code.  Must run after PMM is up and before any
     * user-mode process is created (so LdrMapUserStubPages has pages).
     * ------------------------------------------------------------------ */
    kprintf("=== Phase 6: User-mode SYSCALL stubs ===\n");
    LdrInitUserStubs();

    /* ------------------------------------------------------------------
     * STEP 18 (Phase 4): Virtual File System
     * ------------------------------------------------------------------ */
    kprintf("=== Phase 4: VFS ===\n");
    VfsInitialize();

    /* ------------------------------------------------------------------
     * STEP 19 (Phase 4): InitRD — mount the in-memory initial ramdisk
     * ------------------------------------------------------------------ */
    kprintf("=== Phase 4: InitRD ===\n");
    if (info->initrd_size > 0) {
        void *initrd_virt = (void *)(PHYSMAP_BASE + info->initrd_base);
        InitrdMount(initrd_virt, info->initrd_size);
    } else {
        kprintf("[INITRD] No initial ramdisk provided\n");
    }

    /* ------------------------------------------------------------------
     * STEP 20b (Phase 6): CSRSS — Client/Server Runtime SubSystem
     * ------------------------------------------------------------------ */
    kprintf("=== Phase 6: CSRSS bootstrap ===\n");
    CsrInitialize();

    /* Seed KPCR.KernelRsp with the idle thread's kernel stack top.
     * The scheduler updates this on every context switch. */
    {
        PKPCR kpcr = KiGetCurrentKpcr();
        Thread *idle = sched_current();
        if (kpcr && idle && idle->kernel_stack) {
            kpcr->KernelRsp = (UINT64)((uintptr_t)idle->kernel_stack
                                       + idle->stack_size);
        }
    }

    /* ------------------------------------------------------------------
     * STEP 21: Create test threads, then enable IRQs
     * ------------------------------------------------------------------ */
    /* Validate user-pointer probing against a temporary user mapping */
    KiProbeSelfTest();
    PsSelfTest();                         /* runs once threads do */

    kprintf("=== Creating test threads ===\n");
    sched_create_thread("thread_a",  thread_a,           NULL, 8);
    sched_create_thread("thread_b",  thread_b,           NULL, 8);
    sched_create_thread("mem_test",  memory_test_thread, NULL, 6);

    sched_dump();

    /* ------------------------------------------------------------------
     * STEP 22 (Phase 7): GUI — GDI software renderer, window manager,
     * and the desktop shell.  Once the desktop is painted we silence
     * framebuffer logging so kernel/thread output (which still flows to
     * the serial console) cannot overwrite the rendered UI.
     * ------------------------------------------------------------------ */
    kprintf("=== Phase 7: GDI + Window Manager + Desktop Shell ===\n");
    RamfsInit();                          /* drive C: for the desktop apps */

    /* Devices and networking: PCI scan, e1000 NIC, lwIP + DHCP */
    PciInitialize();
    PnpInit();                            /* the Plug and Play device tree: root, PCI functions */
    AcpiInitialize(rsdp);                 /* power-off, reset, the power button; MADT for SMP */
    UpdateBootWatch();                    /* an update's first start: the watchdogs (fs/update.h; WDAT needs ACPI) */
    IoApicInit();                         /* (masked; the SCI is routed when the interpreter loads) */
    AmlInitialize();                      /* the AML interpreter (a thread): batteries, buttons */
    DisplayInit(&boot_fb);               /* display adapter: modes, page flipping */
    UpdateBootProgress("ACPI and the display");
    VmbusInit();                          /* Hyper-V's devices: disks, input, services (CPU 0, interrupts off) */
    VmbusStart();                         /* (their interrupts, devices added and removed: the "vmbus" thread) */
    PersistInit();                        /* SATA disks; the volume that keeps drive C: */
    DrivesInit();                         /* their NTFS volumes: drives D:, E:, ... */
    UpdateBootProgress("the disks");
    if (!NetInitialize())
        kprintf("[NET] No network (no supported adapter)\n");
    IwlWifiInit();                        /* Intel AC 9560 Wi-Fi: staged bring-up (absent on most machines) */
    AudioInit();                          /* HD Audio and the system mixer */
    UpdateBootProgress("the network and sound");

    /* Windows programs: SSE for user code, NT services, loader */
    UmInit();
    NetRestoreConfig();                   /* manual network settings (kept in the registry) */
    NetRestoreCertificates();             /* imported roots and personal certificates (registry) */
    FwRestore();                          /* the firewall's profiles and rules (registry) */
    WfpRestore();                         /* ... and the filtering engine's persistent filters */

    /* The other CPUs (they copy this CPU's control registers, so after
     * UmInit's SSE setup); they start scheduling once this CPU first lets
     * go of the kernel lock */
    kprintf("=== SMP ===\n");
    IdleInit();                           /* C-states: what the CPU offers (ACPI's _CST later, hal/cstate.c) */
    um_registry_add_cpus(smp_start());
    UpdateBootProgress("the other processors");

    DesktopRestoreDisplayMode();          /* the resolution chosen before the restart */
    if (GdiInitialize()) {
        WmInitialize();
        DesktopInitialize();
        /* Phase 8: input plumbing + interactive desktop event loop. */
        InputInit();
        ps2_init();
        UsbInit();                        /* USB keyboards, mice, hubs and sticks */
        I2cHidInit();                     /* touchpads on I2C (a thread, once ACPI is loaded) */
        /* (above programs and the desktop; kept on CPU 0, whose tick wakes it, so the others can stop theirs) */
        sched_create_pinned_thread("devpoll", device_poll_thread, NULL, PRIO_DEVICE, THREAD_STACK_SIZE);
        /* (a test build stamped "stall" never starts its desktop: the
         * watching thread finds the start stuck and rolls it back) */
        if (strcmp(NovaTestFault(), "stall"))
            sched_create_pinned_thread("desktop", DesktopRun, NULL, PRIO_DESKTOP,   /* (above any program thread, boosted or not; */
                                       THREAD_STACK_SIZE);                       /* it polls on the tick: CPU 0) */
        else
            kprintf("[Kandaka] This kernel is stamped with the test fault \"stall\": its desktop never starts\n");
        kprintf_set_fb_enabled(false);    /* WM owns the screen; logs → serial */
        kprintf("[Kandaka] Desktop event loop started (%dx%d)\n",
                GdiScreenW(), GdiScreenH());
        UpdateBootProgress("the desktop's start");
    } else {
        kprintf("[Kandaka] No framebuffer present; running headless\n");
        UpdateBootGood();                 /* (no desktop to wait for) */
    }

    /* A test build stamped to fail its start (tools/mkupdate.py --fail-boot):
     * the self-tests' broken update stops here, before the desktop counts
     * as reached, and KeFatalStop takes it back to the previous version;
     * the hung one stops answering with interrupts off, and the chipset's
     * watchdog resets the PC (fs/update.h) */
    if (!strcmp(NovaTestFault(), "panic"))
        KPANIC("This kernel is stamped with the test fault \"panic\" (tools/mkupdate.py --fail-boot): it stops before reaching the desktop");
    if (!strcmp(NovaTestFault(), "hang")) {
        kprintf("[Kandaka] This kernel is stamped with the test fault \"hang\": it hangs with interrupts off\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    kprintf("\n[Kandaka] Phase 7 initialized. Enabling interrupts...\n");
    sti();

    UpdateBootDone();                     /* finish (or undo) the update this start tried */
    RecoveryBootDone();                   /* startup repair, when it was chosen */
    ResetBootDone();                      /* the restart after Reset this PC */
    kprintf("[Kandaka] Entering kernel main loop\n");

    bkl_release();                        /* the idle loop needs no lock */
    for (;;) {                            /* CPU 0's idle thread: runs when nothing else is ready */
        sched_yield();
        cpu_idle_wait();
    }
}
