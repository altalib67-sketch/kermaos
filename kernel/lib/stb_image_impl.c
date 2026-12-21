/* stb_image (public domain / MIT, third_party/stb) — JPEG decoding for
 * the media player's MJPEG-in-MP4 video, from memory only. */
#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_THREAD_LOCALS   /* kernel threads have no TLS (%fs base is 0):
                                   stb's flip-on-load locals would fault at %fs-4 */
#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_ONLY_JPEG
#define STBI_ASSERT(x) ((void)0)
#define STBI_NO_SIMD
#define STBI_MALLOC(sz)        kmalloc(sz)
#define STBI_FREE(p)           kfree(p)
#define STBI_REALLOC(p, newsz) realloc((p), (newsz))
#include "../mm/vmm.h"
#include "../../third_party/stb/stb_image.h"
