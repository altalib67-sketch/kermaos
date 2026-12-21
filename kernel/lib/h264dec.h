/*
 * h264dec.h — a small opaque wrapper over h264bsd (third_party/h264bsd,
 * Apache-2.0) for the Media Player: feed MP4 access units in AVCC
 * format (length-prefixed NAL units, with the SPS/PPS taken from the
 * avcC box) and take decoded pictures out as 0xAARRGGBB pixels.
 *
 * Pictures come out in display order, one per access unit for the
 * progressive content this targets.  The decoder is stateful and
 * forward-only: H264DecReset restarts it (a seek backwards).
 */
#pragma once

#include "../include/types.h"

typedef struct H264Dec H264Dec;

/* Open a decoder for a stream whose avcC carried this SPS/PPS and
 * NAL length size (1, 2 or 4 bytes).  NULL on failure. */
H264Dec *H264DecOpen(const UINT8 *sps, UINT32 sps_len,
                     const UINT8 *pps, UINT32 pps_len, int nal_len);

/* Restart the stream (the SPS/PPS are re-fed). */
void H264DecReset(H264Dec *d);

/* Feed one access unit (one MP4 video sample, AVCC format).
 * Returns the number of new pictures this unit produced (>= 0), or
 * -1 on a decode error (the stream is unusable afterwards). */
int H264DecFeed(H264Dec *d, const UINT8 *sample, UINT32 len);

/* Copy the most recently produced picture into @dst (capacity
 * @dst_cap pixels) as 0xAARRGGBB, setting *w/*h to its display size.
 * False when no picture has been produced yet, or when the picture
 * does not fit @dst_cap — *w/*h still report the size needed, so the
 * caller can grow its buffer and retry. */
bool H264DecTake(H264Dec *d, UINT32 *dst, UINT32 dst_cap, int *w, int *h);
/* Pixels in the most recently produced picture (0 before the first) */
UINT32 H264DecMaxPixels(H264Dec *d);

void H264DecClose(H264Dec *d);
