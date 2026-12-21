/* fshim.c — the libc allocation surface the media decoders expect,
 * over the kernel heap (mm/vmm.c).  Only linked into the decoder TUs'
 * objects; no other kernel code calls these names. */
#include "../mm/vmm.h"
#include "../lib/string.h"

void *malloc(size_t n) { return kmalloc(n ? n : 1); }

void *calloc(size_t count, size_t size) { return kzalloc(count * size ? count * size : 1); }

void free(void *p) { kfree(p); }

void *realloc(void *p, size_t n)
{
    if (!p) return malloc(n);
    if (!n) { kfree(p); return NULL; }
    size_t old = ksize(p);
    if (old >= n && kresize(p, n)) return p;
    void *q = kmalloc(n);
    if (!q) return NULL;
    memcpy(q, p, old < n ? old : n);
    kfree(p);
    return q;
}
