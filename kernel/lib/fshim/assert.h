/* Minimal <assert.h> for the vendored decoder TUs (h264bsd): the
 * kernel is freestanding; assertions compile away, as in stb_image's
 * STBI_ASSERT. */
#pragma once
#define assert(x) ((void)0)
