/*
 * printf.h — kernel debug printing
 *
 * kprintf() outputs to both the serial port and the framebuffer console.
 * It's intended for kernel debug/diagnostic output, not user-facing strings.
 *
 * Format specifiers supported:
 *   %d / %i  — signed decimal int (int / long / long long via length modifier)
 *   %u       — unsigned decimal
 *   %x / %X  — lowercase/uppercase hex
 *   %o       — octal
 *   %p       — pointer (= 0x + 16 hex digits)
 *   %s       — null-terminated string
 *   %c       — character
 *   %b       — binary (non-standard, useful for bit flags)
 *   %%       — literal percent
 *
 * Length modifiers:
 *   l   — long
 *   ll  — long long
 *   z   — size_t
 *
 * Flag modifiers:
 *   0   — zero-pad (e.g. %08x)
 *   -   — left-align (not yet implemented, ignored)
 *
 * Width is supported (e.g. %16lx).
 * Precision is NOT supported.
 */

#pragma once

#include "../include/types.h"

/*
 * Print a formatted string to serial + framebuffer.
 */
void kprintf(const char *fmt, ...);

/*
 * Print a formatted string to a fixed-size buffer.
 * Returns the number of characters written (not including NUL terminator).
 * Always NUL-terminates if n > 0.
 */
int ksnprintf(char *buf, size_t n, const char *fmt, ...);

/*
 * Variadic versions.
 */
void kvprintf(const char *fmt, __builtin_va_list ap);
int kvsnprintf(char *buf, size_t n, const char *fmt, __builtin_va_list ap);

/*
 * Early (serial-only) printf for use before the framebuffer is initialized.
 */
void early_printf(const char *fmt, ...);
/* Raw text to the serial port, whole: never interleaved with a kprintf
 * message from another CPU (the Terminal's copy of a program's output) */
void kserial_write(const char *s, size_t n);

/*
 * Enable or disable framebuffer output for kprintf.  Serial output is
 * unaffected.  The desktop shell disables it after painting so kernel
 * log text does not overwrite the rendered UI.
 */
void kprintf_set_fb_enabled(bool enabled);

/* Copy the most recent kernel output (up to cap-1 bytes, NUL-terminated)
 * into out; returns the number of bytes copied. */
size_t klog_read(char *out, size_t cap);

/* The kernel's output from the start, whole up to KLOG_BOOT_SIZE bytes
 * (later output is not kept there): its text and, in *len, its length so
 * far.  Text up to that length never changes. */
#define KLOG_BOOT_SIZE (1024 * 1024 - 4096)
const char *klog_boot_text(size_t *len);

/*
 * Kernel assertion with descriptive panic message.
 */
void KsymBacktraceHere(void);                 /* ke/ksym.c */
/* The kernel cannot go on (a panic, a failed assertion, a fatal CPU
 * exception), just before it halts: the first start of an update restarts
 * the machine instead, so that the boot loader goes back to the previous
 * version (fs/update.c); otherwise this returns and the caller halts */
void KeFatalStop(void);

#define KASSERT(cond)  do {                                          \
    if (__builtin_expect(!(cond), 0)) {                             \
        kprintf_set_fb_enabled(true);  /* a failure stays visible on screen even in a quiet boot */ \
        kprintf("ASSERTION FAILED: %s\n"                            \
                "  at %s:%d in %s()\n",                             \
                #cond, __FILE__, __LINE__, __func__);                \
        KsymBacktraceHere();                                        \
        KeFatalStop();                                              \
        for (;;) { __asm__ volatile ("cli; hlt"); }                 \
    }                                                                \
} while (0)

#define KPANIC(fmt, ...) do {                                        \
    kprintf_set_fb_enabled(true);  /* a panic stays visible on screen even in a quiet boot */ \
    kprintf("\n*** KERNEL PANIC ***\n");                             \
    kprintf("  " fmt "\n", ##__VA_ARGS__);                          \
    kprintf("  at %s:%d in %s()\n", __FILE__, __LINE__, __func__);  \
    KsymBacktraceHere();                                             \
    KeFatalStop();                                                   \
    for (;;) { __asm__ volatile ("cli; hlt"); }                     \
} while (0)
