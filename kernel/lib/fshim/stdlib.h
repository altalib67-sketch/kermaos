/* Minimal <stdlib.h> for the media decoder TUs (minimp3, stb_image):
 * the kernel is freestanding and has no libc headers.  Only what the
 * decoders use; implemented in fshim.c over the kernel heap. */
#pragma once
#include <stddef.h>
void *malloc(size_t n);
void *calloc(size_t count, size_t size);
void *realloc(void *p, size_t n);
void  free(void *p);
static inline int abs(int x) { return x < 0 ? -x : x; }
