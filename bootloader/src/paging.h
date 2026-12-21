/*
 * paging.h — page table setup for the UEFI bootloader
 *
 * The bootloader creates the initial page tables required for the kernel
 * to start executing at its high virtual address, while the bootloader's
 * own code continues to work via identity mapping.
 */

#pragma once

#include "../include/efi.h"

/*
 * Build the initial 4-level (PML4) page tables:
 *
 *  1. Identity map at VA 0x0000000000000000 (keeps bootloader code
 *     valid after CR3 switch, and lets the kernel's earliest code use
 *     physical addresses directly)
 *
 *  2. Map physical memory at PHYSMAP_BASE (0xFFFF800000000000)
 *     using 2 MiB huge pages (NOT 1 GiB pages — those are an optional
 *     CPU feature absent on Atom-class Celerons; see paging.c header)
 *
 *  Both maps span max(PHYSMAP_GIB GiB, framebuffer end): some firmware
 *  places the GOP framebuffer far above RAM (e.g. 256 GiB on Insyde),
 *  and it must be mapped under the new CR3 or the kernel's first
 *  framebuffer touch faults before it has an IDT.
 *
 *  3. Map kernel [phys_base .. phys_base+kernel_size) to
 *     [virt_base .. virt_base+kernel_size) using 4 KiB pages
 *
 * The new CR3 is returned in cr3_out.
 * Memory for the tables is allocated via bs->AllocatePages(EfiLoaderData).
 */
EFI_STATUS paging_build(
    UINT64             kernel_phys_base,
    UINT64             kernel_virt_base,
    UINT64             kernel_size,
    UINT64             fb_base,
    UINT64             fb_size,
    UINT64            *cr3_out,
    EFI_BOOT_SERVICES *bs);

/* Virtual base for the direct physical map */
#define PHYSMAP_BASE  UINT64_C(0xFFFF800000000000)
/* How many GiB to map (64 GiB is plenty for Phase 1) */
#define PHYSMAP_GIB   64
