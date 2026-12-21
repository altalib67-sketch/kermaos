/*
 * h264dec.c — the h264bsd wrapper declared in h264dec.h.
 *
 * h264bsd wants an Annex B stream (start-code-prefixed NAL units) and
 * modifies the bytes it is given, so every access unit is first
 * converted from AVCC into a private scratch buffer.  The SPS/PPS
 * from the avcC box are prepended (as their own unit) whenever the
 * stream (re)starts.  Decoded pictures are taken out through
 * h264bsdNextOutputPictureRGBA — whose u32 words pack 0xFFBBGGRR —
 * and repacked into the player's 0xAARRGGBB, honouring the stream's
 * cropping rectangle when it has one.
 *
 * All of this runs on the media player's 256 KiB-stack worker thread
 * pattern: the heavy state (storage_t, DPB) is heap-allocated here.
 */

#include "h264dec.h"
#include "../lib/string.h"
#include "../mm/vmm.h"
#include "../ke/printf.h"
#include "../../third_party/h264bsd/h264bsd_decoder.h"

struct H264Dec {
    storage_t *st;
    UINT8  *sps, *pps;
    UINT32  sps_len, pps_len;
    int     nal_len;
    UINT8  *ab;                    /* Annex B scratch */
    UINT32  ab_cap;
    UINT32 *pic;                   /* the latest picture, 0xAARRGGBB */
    int     pic_w, pic_h;
    UINT32  pic_cap;               /* pixels @pic holds */
    bool    have_pic;
    bool    broken;
    bool    inited;                /* h264bsdInit ran (Shutdown is owed) */
    UINT32  pic_id;
};

static bool ab_reserve(H264Dec *d, UINT32 need)
{
    if (need <= d->ab_cap) return true;
    UINT8 *nb = kmalloc(need);
    if (!nb) return false;
    kfree(d->ab);
    d->ab = nb;
    d->ab_cap = need;
    return true;
}

/* Append one NAL unit to the scratch as Annex B */
static UINT32 ab_put(UINT8 *out, const UINT8 *nal, UINT32 len)
{
    out[0] = 0; out[1] = 0; out[2] = 0; out[3] = 1;
    memcpy(out + 4, nal, len);
    return len + 4;
}

/* Feed a raw Annex B buffer; count the pictures it produces and keep
 * the latest.  -1 on a hard decode error. */
static int feed_annexb(H264Dec *d, UINT8 *buf, UINT32 len)
{
    int produced = 0;
    int stalls = 0;
    UINT8 *p = buf;
    while (len > 0) {
        UINT32 read = 0;
        UINT32 res = h264bsdDecode(d->st, p, len, d->pic_id++, &read);
        if (read > len) read = len;
        p += read;
        len -= read;
        if (read == 0 && ++stalls > 2) break;   /* no progress: stop */
        if (read) stalls = 0;
        if (res == H264BSD_PIC_RDY) {
            UINT32 id = 0, idr = 0, errs = 0;
            UINT32 cw = h264bsdPicWidth(d->st) * 16;
            UINT32 ch = h264bsdPicHeight(d->st) * 16;
            UINT32 *rgba = h264bsdNextOutputPictureRGBA(d->st, &id, &idr, &errs);
            if (rgba && cw && ch) {
                /* display size/offset from the cropping params */
                UINT32 cf = 0, left = 0, top = 0, dw = cw, dh = ch;
                h264bsdCroppingParams(d->st, &cf, &left, &dw, &top, &dh);
                if (!cf) { left = 0; top = 0; dw = cw; dh = ch; }
                if (left + dw > cw) dw = cw - left;
                if (top + dh > ch) dh = ch - top;
                if (dw && dh && (UINT32)(dw * dh) > d->pic_cap) {
                    UINT32 *np = kmalloc((size_t)dw * dh * sizeof(UINT32));
                    if (np) { kfree(d->pic); d->pic = np; d->pic_cap = dw * dh; }
                }
                if (d->pic && dw && dh) {
                    for (UINT32 y = 0; y < dh; y++) {
                        const UINT32 *src = rgba + (size_t)(top + y) * cw + left;
                        UINT32 *dst = d->pic + (size_t)y * dw;
                        for (UINT32 x = 0; x < dw; x++) {
                            UINT32 v = src[x];       /* 0xFFBBGGRR */
                            dst[x] = 0xFF000000u | ((v & 0xFFu) << 16) |
                                     (v & 0xFF00u) | ((v >> 16) & 0xFFu);
                        }
                    }
                    d->pic_w = (int)dw;
                    d->pic_h = (int)dh;
                    d->have_pic = true;
                }
            }
            produced++;
        } else if (res == H264BSD_ERROR || res == H264BSD_PARAM_SET_ERROR ||
                   res == H264BSD_MEMALLOC_ERROR) {
            kprintf("[H264] decode error (status %u)\n", res);
            return -1;
        }
    }
    return produced;
}

H264Dec *H264DecOpen(const UINT8 *sps, UINT32 sps_len,
                     const UINT8 *pps, UINT32 pps_len, int nal_len)
{
    if (!sps || !sps_len || !pps || !pps_len) return NULL;
    if (nal_len != 1 && nal_len != 2 && nal_len != 4) return NULL;
    H264Dec *d = kzalloc(sizeof(H264Dec));
    if (!d) return NULL;
    d->st = kzalloc(sizeof(storage_t));
    d->sps = kmalloc(sps_len);
    d->pps = kmalloc(pps_len);
    if (!d->st || !d->sps || !d->pps) { H264DecClose(d); return NULL; }
    memcpy(d->sps, sps, sps_len);
    memcpy(d->pps, pps, pps_len);
    d->sps_len = sps_len;
    d->pps_len = pps_len;
    d->nal_len = nal_len;
    H264DecReset(d);
    if (d->broken) { H264DecClose(d); return NULL; }
    return d;
}

void H264DecReset(H264Dec *d)
{
    if (!d || !d->st) return;
    if (d->inited) h264bsdShutdown(d->st);
    memset(d->st, 0, sizeof(storage_t));
    if (h264bsdInit(d->st, 0) != 0) { d->broken = true; return; }
    d->inited = true;
    d->have_pic = false;
    d->broken = false;
    d->pic_id = 0;
    /* the parameter sets lead the stream again */
    if (ab_reserve(d, d->sps_len + d->pps_len + 8)) {
        UINT32 n = ab_put(d->ab, d->sps, d->sps_len);
        n += ab_put(d->ab + n, d->pps, d->pps_len);
        if (feed_annexb(d, d->ab, n) < 0) d->broken = true;
    }
}

int H264DecFeed(H264Dec *d, const UINT8 *sample, UINT32 len)
{
    if (!d || d->broken || !sample || !len) return -1;
    /* worst case: every NAL is minimal, 5 scratch bytes per 1 data byte */
    if (!ab_reserve(d, len + len / 2 + 64)) return -1;
    UINT32 out = 0;
    UINT32 pos = 0;
    while (pos + (UINT32)d->nal_len <= len) {
        UINT32 nl = 0;
        for (int i = 0; i < d->nal_len; i++) nl = (nl << 8) | sample[pos + i];
        pos += (UINT32)d->nal_len;
        if (!nl || pos + nl > len) break;
        out += ab_put(d->ab + out, sample + pos, nl);
        pos += nl;
    }
    if (!out) return 0;
    int n = feed_annexb(d, d->ab, out);
    if (n < 0) d->broken = true;
    return n;
}

bool H264DecTake(H264Dec *d, UINT32 *dst, UINT32 dst_cap, int *w, int *h)
{
    if (w) *w = d ? d->pic_w : 0;
    if (h) *h = d ? d->pic_h : 0;
    if (!d || !d->have_pic || !dst) return false;
    /* never write past the caller's buffer: refuse and report the size
     * (the coded size is not knowable before the first picture, so a
     * caller must be able to grow and retry) */
    if ((UINT32)d->pic_w * (UINT32)d->pic_h > dst_cap) return false;
    memcpy(dst, d->pic, (size_t)d->pic_w * d->pic_h * sizeof(UINT32));
    return true;
}

UINT32 H264DecMaxPixels(H264Dec *d)
{
    /* the latest picture's size; 0 until the first picture is produced */
    return d ? d->pic_cap : 0;
}

void H264DecClose(H264Dec *d)
{
    if (!d) return;
    if (d->st) {
        if (d->inited) h264bsdShutdown(d->st);
        kfree(d->st);
    }
    kfree(d->sps);
    kfree(d->pps);
    kfree(d->ab);
    kfree(d->pic);
    kfree(d);
}
