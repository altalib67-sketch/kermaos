#!/usr/bin/env bash
# create-disk.sh — Create a bootable UEFI disk image
#
# Usage: create-disk.sh <output.img> <bootx64.efi> <kernel.elf> [files dir]
#
# Creates a raw disk image with:
#   - GPT partition table
#   - One EFI System Partition (FAT32, at least 128 MiB; NovaOS also keeps drive C: here
#     under \NOVA\C when no data disk is attached)
#   - File layout:
#       /EFI/BOOT/BOOTX64.EFI   — bootloader (auto-discovered by UEFI firmware)
#       /EFI/KANDAKA/kernel.elf    — kernel ELF (loaded by bootloader)
#       /EFI/KANDAKA/Files/...     — the files beside the kernel: wallpapers, icon
#                                 sets, pictures (the files dir, by default
#                                 userland/files; installed on drive C: at the
#                                 same path, see kernel/fs/bootfiles.h)
#
# Requires: dd, mkdosfs (mkfs.fat), mtools (mformat, mmd, mcopy)
# Install:  sudo apt install mtools dosfstools

set -euo pipefail

DISK_IMG="${1:-nova.img}"
BOOTLOADER="${2:-bootx64.efi}"
KERNEL="${3:-kernel.elf}"
FILES="${4:-$(dirname "$0")/../userland/files}"

DISK_SIZE_MB=128

# -------------------------------------------------------------------------
# Validation
# -------------------------------------------------------------------------

for bin in dd mkdosfs mformat mmd mcopy; do
    if ! command -v "$bin" &>/dev/null; then
        echo "ERROR: '$bin' not found. Install with: sudo apt install mtools dosfstools" >&2
        exit 1
    fi
done

if [ ! -f "$BOOTLOADER" ]; then
    echo "ERROR: Bootloader not found: $BOOTLOADER" >&2
    exit 1
fi

if [ ! -f "$KERNEL" ]; then
    echo "ERROR: Kernel not found: $KERNEL" >&2
    exit 1
fi

# -------------------------------------------------------------------------
# Create the raw disk image
# -------------------------------------------------------------------------

# Bundled application payloads may exceed the original 128 MiB ESP.
# Keep the installed kernel/loader and one similarly sized staged update
# together: updating must not overwrite the running image before trial boot.
# Add 32 MiB for FAT metadata, update markers and persisted configuration,
# then round up to a 32 MiB boundary with the original minimum size.
PAYLOAD_BYTES=$(( $(stat -c %s "$KERNEL") + $(stat -c %s "$BOOTLOADER") ))
PAYLOAD_MB=$(( (PAYLOAD_BYTES + 1048575) / 1048576 ))
# The files beside the kernel once (an update replaces only the kernel and loader)
FILES_BYTES=0
if [ -d "$FILES" ]; then FILES_BYTES=$(find "$FILES" -type f -printf '%s\n' | awk '{s+=$1} END {print s+0}'); fi
FILES_MB=$(( (FILES_BYTES + 1048575) / 1048576 ))
REQUIRED_MB=$(( ((2 * PAYLOAD_MB + FILES_MB + 32 + 31) / 32) * 32 ))
if (( REQUIRED_MB > DISK_SIZE_MB )); then DISK_SIZE_MB=$REQUIRED_MB; fi

echo "Creating ${DISK_SIZE_MB} MiB disk image: $DISK_IMG"

rm -f "$DISK_IMG"
truncate -s ${DISK_SIZE_MB}M "$DISK_IMG"            # sparse: only what is written takes space

# Format as FAT32 with mformat (no partition table — simple ESP image)
# UEFI can boot from a bare FAT32 image or from an image with a GPT + ESP.
# For simplicity in Phase 1 we use a flat FAT32 image that QEMU can use
# directly as a virtual hard disk. OVMF will find BOOTX64.EFI automatically.
mformat -i "$DISK_IMG" -F -v "KANDAKA_EFI" ::

# -------------------------------------------------------------------------
# Create directory structure
# -------------------------------------------------------------------------

echo "Creating EFI directory structure..."
mmd -i "$DISK_IMG" ::/EFI
mmd -i "$DISK_IMG" ::/EFI/BOOT
mmd -i "$DISK_IMG" ::/EFI/KANDAKA

# -------------------------------------------------------------------------
# Copy files
# -------------------------------------------------------------------------

echo "Copying bootloader: $BOOTLOADER -> ::/EFI/BOOT/BOOTX64.EFI"
mcopy -i "$DISK_IMG" "$BOOTLOADER" ::/EFI/BOOT/BOOTX64.EFI

echo "Copying kernel: $KERNEL -> ::/EFI/KANDAKA/kernel.elf"
mcopy -i "$DISK_IMG" "$KERNEL" ::/EFI/KANDAKA/kernel.elf

if [ -d "$FILES" ] && [ -n "$(ls -A "$FILES")" ]; then
    echo "Copying the files beside the kernel: $FILES -> ::/EFI/KANDAKA/Files"
    mmd -i "$DISK_IMG" ::/EFI/KANDAKA/Files
    mcopy -s -i "$DISK_IMG" "$FILES"/* ::/EFI/KANDAKA/Files/
fi

# -------------------------------------------------------------------------
# Verify
# -------------------------------------------------------------------------

echo ""
echo "Disk image contents:"
mdir -i "$DISK_IMG" -s ::
echo ""
echo "Image created: $DISK_IMG ($(du -h "$DISK_IMG" | cut -f1))"
