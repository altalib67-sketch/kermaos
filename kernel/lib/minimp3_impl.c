/* minimp3 (CC0, https://github.com/lieff/minimp3) — the MP3 decoder,
 * compiled for the kernel: no SIMD (the kernel builds -mno-sse2), no
 * stdio; allocation and string functions come from fshim. */
#define MINIMP3_IMPLEMENTATION
#define MINIMP3_NO_SIMD
#include "minimp3.h"
