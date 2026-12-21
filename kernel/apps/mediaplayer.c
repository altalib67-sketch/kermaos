/*
 * mediaplayer.c — Media Player: plays WAV and MP3 audio and MP4 video
 * through the system mixer (drivers/audio.c).
 *
 * What it decodes, honestly:
 *   .wav  RIFF: PCM 8/16/24/32-bit and 32-bit float, mono or stereo
 *         (more channels: the first two are used).
 *   .mp3  MPEG-1/2/2.5 Layer III via minimp3 (CC0, lib/minimp3.h),
 *         ID3v2 tags skipped.
 *   .mp4  ISO BMFF, demuxed here.  Video: MJPEG (stb_image's JPEG
 *         decoder, third_party/stb) — including ffmpeg's habit of
 *         putting JPEG frames under an 'mp4v' entry, which is sniffed
 *         from the first frame's SOI marker — and H.264 ('avc1',
 *         Baseline/Main profiles) via h264bsd (Apache-2.0,
 *         third_party/h264bsd, wrapped by lib/h264dec.c), decoded on
 *         demand by a dedicated worker thread (the desktop thread's
 *         16 KiB stack cannot hold a decoder).  H.264 High profile is
 *         recognised from the SPS and reported as not supported:
 *         h264bsd's parser has no High SPS block and its macroblock
 *         layer no 8x8 transform.  Audio: MP3 (a bare '.mp3' entry, or 'mp4a' whose
 *         esds names an MP3 object type) and 16/24/32-bit PCM ('sowt'
 *         big-endian, 'twos' little-endian).  MPEG-4 Part 2 video and
 *         AAC audio are recognised and reported as not supported —
 *         never faked; an H.264+AAC file plays its video silently and
 *         its info line says the audio is AAC.
 *
 * Decoding runs on a worker thread with a 256 KiB stack: minimp3's
 * decode_frame alone wants ~17 KiB, more than a whole ordinary kernel
 * thread stack (16 KiB).  The worker decodes a private copy of the
 * file into a MediaInfo; the window's on_tick adopts the result (a CAS
 * on the job's state decides who frees it).  Audio is decoded fully to
 * 16-bit stereo PCM at its own rate — the mixer converts to the
 * device's rate — and fed to a playback stream a chunk at a time from
 * on_tick; the stream's played counter is the clock.  Video frames are
 * decoded one at a time as their presentation time arrives, driven by
 * the audio clock (or the tick clock for silent files).  PCM is capped
 * at PCM_CAP frames (~5.5 minutes at 48 kHz); longer files play their
 * first part and say so.  (v5: the cap came down from 26M frames —
 * ~104 MB held while the window stays open is memory a 3.2 GiB machine
 * misses when a browser starts; everything the player allocates is
 * freed on stop/close/file-switch, see mp_clear.)
 */

#include "apps.h"
#include "../lib/string.h"
#include "../mm/vmm.h"
#include "../ke/printf.h"
#include "../ke/scheduler.h"
#include "../drivers/audio.h"
#include "../lib/minimp3.h"
#include "../lib/h264dec.h"

extern unsigned char *stbi_load_from_memory(const unsigned char *buffer, int len,
                                            int *x, int *y, int *comp, int req_comp);
extern void stbi_image_free(void *retval_from_stbi_load);

#define TB_H     40                 /* toolbar (file list header / back row) */
#define VID_H    296                /* video / cover area */
#define SEEK_Y   (TB_H + VID_H + 10)
#define SEEK_H   18
#define BTN_Y    (SEEK_Y + SEEK_H + 10)
#define BTN_H    34
#define STAT_Y   (BTN_Y + BTN_H + 8)
#define ROW_H    30
#define PCM_CAP  (16u * 1000u * 1000u)   /* frames of decoded audio kept (~64 MB max) */

#define VC_NONE  0
#define VC_MJPEG 1
#define VC_UNSUP 2                  /* a video codec we cannot decode */
#define VC_H264  3                  /* avc1 via h264bsd (lib/h264dec.c) */

typedef struct {
    UINT64 off;                     /* the sample's bytes in the file */
    UINT32 size;
    UINT32 pts_ms;
} MSample;

/* Everything a decode produces (and the inputs the MP4 code needs) */
typedef struct {
    const UINT8 *data;              /* the file's bytes (the job's copy) */
    UINT32 size;
    const char *name;
    INT16  *pcm;
    UINT32  frames, rate;
    bool    trunc;
    int     vcodec;                 /* VC_* */
    int     vw, vh;
    MSample *vsamp;
    int     nvsamp;
    UINT32  dur_ms;
    /* H.264: the avcC parameter sets (owned, freed with the info) */
    UINT8  *sps, *pps;
    UINT32  sps_len, pps_len;
    int     nal_len;                /* AVCC NAL length size: 1, 2 or 4 */
    char    info[128];
    char    err[160];
} MediaInfo;

typedef struct MpJob MpJob;

typedef struct {
    RamNode *dir;                   /* the folder (list / stepping), referenced */
    RamNode *file;                  /* the file loaded, or NULL: file list; referenced */
    MpJob   *job;                   /* a decode in flight, or NULL */

    /* decoded audio (interleaved s16 stereo at @rate) */
    INT16  *pcm;
    UINT32  frames, rate;
    bool    pcm_trunc;

    /* video (MP4) */
    int     vcodec;                 /* VC_* */
    int     vw, vh;
    MSample *vsamp;
    int     nvsamp;
    UINT32 *px;                     /* the frame on screen, 0xAARRGGBB */
    int     pxw, pxh, shown;        /* shown: vsamp index of @px, -1 none */
    UINT32  dur_ms;                 /* total duration (video or audio) */

    /* H.264 (vcodec == VC_H264): the avcC parameter sets, and the
     * decode service run by the "mp-video" worker thread.  The worker
     * owns the H264Dec and the staging picture; the window thread only
     * posts @h264_req (a display index) and adopts the staging picture
     * once @h264_stage_idx covers it.  @h264_gen is bumped whenever
     * the loaded file changes; the worker drops everything and
     * restarts its decoder, and mp_clear waits for @h264_active to
     * clear before freeing the sample table it reads. */
    UINT8  *sps, *pps;
    UINT32  sps_len, pps_len;
    int     nal_len;
    volatile int  h264_req;         /* display index wanted, -1 none */
    volatile int  h264_stage_idx;   /* display index published, -1 none */
    UINT32 *h264_stage[2];          /* staging pictures (worker's) */
    UINT32  h264_stage_cap[2];      /* pixels each staging buffer holds */
    volatile int  h264_stage_pub;   /* which staging buffer is published */
    int     h264_stage_w, h264_stage_h;
    volatile bool h264_copying;     /* the window is copying staging out */
    volatile int  h264_gen;
    volatile bool h264_active;      /* the worker is inside a burst */
    volatile bool h264_err;         /* the stream failed to decode */
    bool    video_started;          /* the worker thread was created */
    volatile bool video_up;         /* the worker thread is running */
    volatile bool video_dead;       /* the window is closing: exit */

    /* playback */
    int     stream;                 /* the mixer's stream, or -1 */
    bool    playing;
    UINT32  anchor;                 /* frame the stream's counters started at */
    UINT32  fed;                    /* frames handed to the stream */
    UINT32  vid_anchor_ms;          /* silent files: position at @vid_t0 */
    UINT64  vid_t0;
    bool    seek_drag;
    int     volume;                 /* 0..100, the system (master) volume */
    UINT32  log_sec;                /* the last second logged to serial */

    char    info[128];              /* "MP3 - 44.1 kHz stereo" */
    char    err[160];               /* why the file cannot play ("" if it can) */
} Player;

/* A decode handed to the worker thread.  @state: 0 running, 1 done
 * (the window frees it), 3 cancelled (the worker frees it); a CAS
 * claims each transition so exactly one side frees the job. */
struct MpJob {
    UINT8 *data;                    /* a private copy of the file's bytes */
    int    kind;                    /* 1 wav, 2 mp3, 3 mp4 */
    char   name[RAMFS_NAME_MAX];
    MediaInfo mi;
    volatile int state;
};

static Player *g_mp;                /* the one Media Player window's state */
static WND    *g_mp_wnd;

static bool ends_ci(const char *s, const char *ext)
{
    size_t n = strlen(s), e = strlen(ext);
    if (n < e) return false;
    for (size_t i = 0; i < e; i++)
        if ((s[n - e + i] | 0x20) != (ext[i] | 0x20)) return false;
    return true;
}

static bool is_media(const RamNode *f)
{
    return f && !f->dir && (ends_ci(f->name, ".wav") || ends_ci(f->name, ".mp3") ||
                            ends_ci(f->name, ".mp4"));
}

/* ------------------------------------------------------------------ */
/* Decoded-audio sink: a growing s16 stereo buffer                     */
/* ------------------------------------------------------------------ */
typedef struct { INT16 *buf; UINT32 frames, cap; bool trunc; } PcmSink;

static bool sink_put(PcmSink *s, const INT16 *frames, UINT32 n)
{
    if (s->trunc) return false;
    if (s->frames + n > PCM_CAP) { n = PCM_CAP - s->frames; s->trunc = true; }
    if (s->frames + n > s->cap) {
        UINT32 cap = s->cap ? s->cap : 1u << 16;
        while (cap < s->frames + n) cap *= 2;
        INT16 *nb = kmalloc((size_t)cap * 2 * sizeof(INT16));
        if (!nb) { s->trunc = true; return false; }
        if (s->buf) { memcpy(nb, s->buf, (size_t)s->frames * 2 * sizeof(INT16)); kfree(s->buf); }
        s->buf = nb; s->cap = cap;
    }
    memcpy(s->buf + (size_t)s->frames * 2, frames, (size_t)n * 2 * sizeof(INT16));
    s->frames += n;
    return !s->trunc;
}

/* ------------------------------------------------------------------ */
/* WAV                                                                 */
/* ------------------------------------------------------------------ */
static UINT16 rd16(const UINT8 *p) { return (UINT16)(p[0] | (p[1] << 8)); }
static UINT32 rd32(const UINT8 *p) { return (UINT32)p[0] | ((UINT32)p[1] << 8) |
                                          ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24); }

static INT16 pcm_sample(const UINT8 *p, int fmt, int bits)
{
    if (fmt == 3) {                              /* 32-bit float */
        float f; memcpy(&f, p, 4);
        if (f > 1.0f) f = 1.0f; else if (f < -1.0f) f = -1.0f;
        return (INT16)(f * 32767.0f);
    }
    switch (bits) {
    case 8:  return (INT16)(((int)p[0] - 128) << 8);
    case 16: return (INT16)rd16(p);
    case 24: { INT32 v = (INT32)(p[0] | (p[1] << 8) | (p[2] << 16));
               if (v & 0x800000) v |= ~0xFFFFFF; return (INT16)(v >> 8); }
    case 32: return (INT16)(((INT32)rd32(p)) >> 16);
    }
    return 0;
}

static bool wav_decode(MediaInfo *m, const UINT8 *d, UINT32 n, PcmSink *sink)
{
    if (n < 44 || memcmp(d, "RIFF", 4) || memcmp(d + 8, "WAVE", 4)) return false;
    int fmt = 0, channels = 0, bits = 0, block = 0;
    UINT32 rate = 0;
    const UINT8 *data = NULL; UINT32 dlen = 0;
    for (UINT32 off = 12; off + 8 <= n; ) {
        UINT32 sz = rd32(d + off + 4);
        if (off + 8 + sz > n) sz = n - off - 8;
        if (!memcmp(d + off, "fmt ", 4) && sz >= 16) {
            fmt = rd16(d + off + 8); channels = rd16(d + off + 10);
            rate = rd32(d + off + 12); bits = rd16(d + off + 22);
            block = rd16(d + off + 20);
        } else if (!memcmp(d + off, "data", 4)) {
            data = d + off + 8; dlen = sz;
        }
        off += 8 + sz + (sz & 1);
    }
    if (!data || !channels || !rate || (fmt != 1 && fmt != 3)) return false;
    if (bits != 8 && bits != 16 && bits != 24 && bits != 32) return false;
    if (!block) block = channels * (bits / 8);
    UINT32 nfr = dlen / (UINT32)block, bps = bits / 8;
    INT16 tmp[2];
    for (UINT32 i = 0; i < nfr; i++) {
        const UINT8 *f = data + (size_t)i * block;
        tmp[0] = pcm_sample(f, fmt, bits);
        tmp[1] = channels > 1 ? pcm_sample(f + bps, fmt, bits) : tmp[0];
        if (!sink_put(sink, tmp, 1)) break;
    }
    m->rate = rate;
    ksnprintf(m->info, sizeof(m->info), "WAV - %u.%u kHz %s",
              rate / 1000, (rate % 1000) / 100, channels > 1 ? "stereo" : "mono");
    return sink->frames > 0;
}

/* ------------------------------------------------------------------ */
/* MP3 (minimp3) over a byte range                                     */
/* ------------------------------------------------------------------ */
static bool mp3_decode_range(MediaInfo *m, const UINT8 *d, UINT32 n, PcmSink *sink)
{
    UINT32 off = 0;
    if (n > 10 && !memcmp(d, "ID3", 3)) {        /* ID3v2: skip the tag */
        UINT32 sz = ((UINT32)(d[6] & 0x7F) << 21) | ((UINT32)(d[7] & 0x7F) << 14) |
                    ((UINT32)(d[8] & 0x7F) << 7) | (d[9] & 0x7F);
        off = 10 + sz;
        if (off >= n) return false;
    }
    /* The decoder state and frame buffers live on the heap too: this
     * function runs on the worker thread, whose stack is big but not
     * bottomless. */
    mp3dec_t *dec = kmalloc(sizeof(mp3dec_t));
    INT16 *frame = kmalloc(MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(INT16));
    INT16 *stereo = kmalloc(MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(INT16));
    if (!dec || !frame || !stereo) {
        kfree(dec); kfree(frame); kfree(stereo);
        return false;
    }
    mp3dec_init(dec);
    bool any = false;
    while (off + 4 <= n) {
        mp3dec_frame_info_t fi;
        int samples = mp3dec_decode_frame(dec, d + off, n - off, frame, &fi);
        if (samples > 0) {
            if (!any) {
                m->rate = (UINT32)fi.hz;
                ksnprintf(m->info, sizeof(m->info), "MP3 - %d.%d kHz %s, %d kbps",
                          fi.hz / 1000, (fi.hz % 1000) / 100,
                          fi.channels > 1 ? "stereo" : "mono", fi.bitrate_kbps);
                any = true;
            }
            INT16 *src = frame;
            if (fi.channels == 1) {
                for (int i = 0; i < samples; i++) stereo[2 * i] = stereo[2 * i + 1] = frame[i];
                src = stereo;
            }
            if (!sink_put(sink, src, (UINT32)samples)) break;
            off += fi.frame_bytes;
        } else if (fi.frame_bytes > 0) {
            off += fi.frame_bytes;               /* a frame with no samples */
        } else {
            off++;                               /* resync */
        }
    }
    kfree(dec); kfree(frame); kfree(stereo);
    return any && sink->frames > 0;
}

/* ------------------------------------------------------------------ */
/* MP4 demux                                                           */
/* ------------------------------------------------------------------ */
static UINT16 be16(const UINT8 *p) { return (UINT16)((p[0] << 8) | p[1]); }
static UINT32 be32(const UINT8 *p) { return ((UINT32)p[0] << 24) | ((UINT32)p[1] << 16) |
                                            ((UINT32)p[2] << 8) | (UINT32)p[3]; }
static UINT64 be64(const UINT8 *p) { return ((UINT64)be32(p) << 32) | be32(p + 4); }
static UINT32 fcc(const UINT8 *p) { return ((UINT32)p[0] << 24) | ((UINT32)p[1] << 16) |
                                           ((UINT32)p[2] << 8) | (UINT32)p[3]; }
#define FCC(a, b, c, d) (((UINT32)(a) << 24) | ((UINT32)(b) << 16) | ((UINT32)(c) << 8) | (UINT32)(d))

typedef struct { UINT64 start, end; } Range;   /* a box's payload */

/* The next box inside [pos, end); on success *pos is past it */
static bool box_next(const UINT8 *d, UINT64 end, UINT64 *pos, UINT32 *type, Range *r)
{
    UINT64 p = *pos;
    if (p + 8 > end) return false;
    UINT64 size = be32(d + p);
    UINT64 hdr = 8;
    if (size == 1) { if (p + 16 > end) return false; size = be64(d + p + 8); hdr = 16; }
    else if (size == 0) size = end - p;
    if (size < hdr || p + size > end) return false;
    *type = fcc(d + p + 4);
    r->start = p + hdr; r->end = p + size;
    *pos = p + size;
    return true;
}

static bool box_find(const UINT8 *d, Range in, UINT32 type, Range *out)
{
    UINT64 pos = in.start;
    UINT32 t; Range r;
    while (box_next(d, in.end, &pos, &t, &r))
        if (t == type) { *out = r; return true; }
    return false;
}

typedef struct {
    int     kind;                   /* 'v' video, 'a' audio */
    UINT32  codec;
    UINT32  timescale;
    int     width, height;          /* video */
    int     channels, srate, sbits; /* audio */
    int     mp3_object;             /* 'mp4a' esds objectTypeIndication, or 0 */
    UINT8  *sps, *pps;              /* 'avc1': the avcC parameter sets */
    UINT32  sps_len, pps_len;
    int     nal_len;                /* 'avc1': AVCC NAL length size */
    UINT32 *sizes;
    UINT64 *offs;
    UINT32 *pts_ms;
    int     nsamp;
} Trak;

static void trak_free(Trak *t)
{
    kfree(t->sizes); kfree(t->offs); kfree(t->pts_ms);
    kfree(t->sps); kfree(t->pps);
    t->sizes = NULL; t->offs = NULL; t->pts_ms = NULL; t->nsamp = 0;
    t->sps = NULL; t->pps = NULL; t->sps_len = t->pps_len = 0;
}

/* Parse one trak's sample tables; false on a malformed file */
static bool trak_parse(const UINT8 *d, Range trak_r, Trak *t)
{
    memset(t, 0, sizeof(*t));
    Range mdia, minf, stbl, r;
    if (!box_find(d, trak_r, FCC('m', 'd', 'i', 'a'), &mdia)) return false;
    if (box_find(d, mdia, FCC('m', 'd', 'h', 'd'), &r) && r.end - r.start >= 24) {
        const UINT8 *m = d + r.start;
        if (m[0] == 1) { t->timescale = be32(m + 20); }
        else           { t->timescale = be32(m + 12); }
    }
    if (box_find(d, mdia, FCC('h', 'd', 'l', 'r'), &r) && r.end - r.start >= 12) {
        UINT32 h = fcc(d + r.start + 8);
        t->kind = h == FCC('v', 'i', 'd', 'e') ? 'v' : h == FCC('s', 'o', 'u', 'n') ? 'a' : 0;
    }
    if (!t->kind || !box_find(d, mdia, FCC('m', 'i', 'n', 'f'), &minf) ||
        !box_find(d, minf, FCC('s', 't', 'b', 'l'), &stbl))
        return false;

    /* stsd: the first sample entry describes the codec */
    if (box_find(d, stbl, FCC('s', 't', 's', 'd'), &r) && r.end - r.start >= 16) {
        const UINT8 *e = d + r.start + 8;            /* past version/flags + count */
        UINT32 esz = be32(e);
        t->codec = fcc(e + 4);
        if (t->kind == 'v' && esz >= 40) {
            t->width = be16(e + 32); t->height = be16(e + 34);
        }
        if (t->codec == FCC('a', 'v', 'c', '1')) {
            /* 'avc1': find the avcC box inside the sample entry and
             * lift the SPS/PPS and the NAL length size out of it —
             * the H.264 decoder is configured from these, and the
             * samples themselves carry no parameter sets. */
            UINT64 lim = r.start + 8 + esz; if (lim > r.end) lim = r.end;
            for (UINT64 q = r.start + 16; q + 8 <= lim; q++) {
                if (memcmp(d + q, "avcC", 4)) continue;
                const UINT8 *a = d + q + 4;          /* the avcC payload */
                UINT64 left = lim - (q + 4);
                if (left < 7 || a[0] != 1) break;    /* configurationVersion */
                t->nal_len = (a[4] & 3) + 1;
                UINT32 nsps = a[5] & 0x1F;
                UINT64 o = 6;
                for (UINT32 i = 0; i < nsps && o + 2 <= left; i++) {
                    UINT32 sl = be16(a + o); o += 2;
                    if (o + sl > left) break;
                    if (i == 0 && sl && !t->sps) {
                        t->sps = kmalloc(sl);
                        if (t->sps) { memcpy(t->sps, a + o, sl); t->sps_len = sl; }
                    }
                    o += sl;
                }
                if (o < left) {
                    UINT32 npps = a[o++];
                    for (UINT32 i = 0; i < npps && o + 2 <= left; i++) {
                        UINT32 pl = be16(a + o); o += 2;
                        if (o + pl > left) break;
                        if (i == 0 && pl && !t->pps) {
                            t->pps = kmalloc(pl);
                            if (t->pps) { memcpy(t->pps, a + o, pl); t->pps_len = pl; }
                        }
                        o += pl;
                    }
                }
                break;
            }
        }
        if (t->kind == 'a' && esz >= 36) {
            t->channels = be16(e + 24);
            t->sbits = be16(e + 26);
            t->srate = be32(e + 32) >> 16;
            /* 'mp4a': find the esds box inside the entry and read its
             * DecoderConfig objectTypeIndication (0x40 AAC, 0x6A/0x6B MP3) */
            if (t->codec == FCC('m', 'p', '4', 'a')) {
                UINT64 lim = r.start + 8 + esz; if (lim > r.end) lim = r.end;
                for (UINT64 q = r.start + 8 + 36; q + 8 <= lim; q++) {
                    if (memcmp(d + q, "esds", 4)) continue;
                    const UINT8 *s = d + q + 4;      /* past "esds" */
                    UINT64 left = lim - (q + 4);
                    if (left < 10) break;
                    s += 4; left -= 4;               /* version/flags */
                    /* walk descriptors: tag, expandable length, payload */
                    for (int hop = 0; hop < 3 && left >= 2; hop++) {
                        UINT8 tag = s[0];
                        UINT32 len = 0; UINT64 used = 1;
                        while (used <= 4 && used < left) {
                            UINT8 b = s[used++];
                            len = (len << 7) | (b & 0x7F);
                            if (!(b & 0x80)) break;
                        }
                        if (tag == 0x04 && len >= 1 && left >= used + 1) {
                            t->mp3_object = s[used];
                            break;
                        }
                        if (tag == 0x03) {           /* step into the ES descriptor */
                            if (len < 3 || left < used + 3) break;
                            s += used + 3; left -= used + 3;
                            continue;
                        }
                        break;
                    }
                    break;
                }
            }
        }
    }

    /* stsz */
    UINT32 fixed = 0, count = 0;
    if (box_find(d, stbl, FCC('s', 't', 's', 'z'), &r) && r.end - r.start >= 12) {
        fixed = be32(d + r.start + 4);
        count = be32(d + r.start + 8);
    }
    if (!count || count > 4000000) return false;
    t->nsamp = (int)count;
    t->sizes = kmalloc(count * sizeof(UINT32));
    t->offs = kmalloc(count * sizeof(UINT64));
    t->pts_ms = kzalloc(count * sizeof(UINT32));
    if (!t->sizes || !t->offs || !t->pts_ms) return false;
    if (fixed) {
        for (UINT32 i = 0; i < count; i++) t->sizes[i] = fixed;
    } else {
        if (!box_find(d, stbl, FCC('s', 't', 's', 'z'), &r) ||
            r.end - r.start < 12 + (UINT64)count * 4) return false;
        for (UINT32 i = 0; i < count; i++) t->sizes[i] = be32(d + r.start + 12 + (size_t)i * 4);
    }

    /* chunk offsets (stco / co64) and the run table (stsc) -> offs[] */
    UINT64 *coff = NULL; UINT32 ncoff = 0;
    bool co64 = false;
    if (box_find(d, stbl, FCC('c', 'o', '6', '4'), &r)) co64 = true;
    else if (!box_find(d, stbl, FCC('s', 't', 'c', 'o'), &r)) return false;
    if (r.end - r.start < 8) return false;
    ncoff = be32(d + r.start + 4);
    if (!ncoff || ncoff > 1000000 || r.end - r.start < 8 + (UINT64)ncoff * (co64 ? 8 : 4)) return false;
    coff = kmalloc(ncoff * sizeof(UINT64));
    if (!coff) return false;
    for (UINT32 i = 0; i < ncoff; i++)
        coff[i] = co64 ? be64(d + r.start + 8 + (size_t)i * 8) : be32(d + r.start + 8 + (size_t)i * 4);

    typedef struct { UINT32 first, per; } Stsc;
    Stsc *sc = NULL; UINT32 nsc = 0;
    if (box_find(d, stbl, FCC('s', 't', 's', 'c'), &r) && r.end - r.start >= 8) {
        nsc = be32(d + r.start + 4);
        if (nsc && nsc <= 100000 && r.end - r.start >= 8 + (UINT64)nsc * 12) {
            sc = kmalloc(nsc * sizeof(Stsc));
            if (sc) for (UINT32 i = 0; i < nsc; i++) {
                sc[i].first = be32(d + r.start + 8 + (size_t)i * 12);
                sc[i].per = be32(d + r.start + 12 + (size_t)i * 12);
            }
        }
    }
    if (!sc) { kfree(coff); return false; }
    {
        UINT32 si = 0;
        for (UINT32 c = 0; c < ncoff && si < count; c++) {
            UINT32 per = 1;
            for (UINT32 i = 0; i < nsc; i++)
                if (sc[i].first <= c + 1) per = sc[i].per;
            UINT64 o = coff[c];
            for (UINT32 k = 0; k < per && si < count; k++, si++) {
                t->offs[si] = o;
                o += t->sizes[si];
            }
        }
        if (si < count) { kfree(coff); kfree(sc); return false; }
    }
    kfree(coff); kfree(sc);

    /* stts -> per-sample start times in ms */
    if (box_find(d, stbl, FCC('s', 't', 't', 's'), &r) && r.end - r.start >= 8) {
        UINT32 n = be32(d + r.start + 4);
        UINT64 acc = 0; UINT32 si = 0;
        for (UINT32 i = 0; i < n && si < count; i++) {
            if (r.start + 8 + (UINT64)i * 8 + 8 > r.end) break;
            UINT32 cnt = be32(d + r.start + 8 + (size_t)i * 8);
            UINT32 delta = be32(d + r.start + 12 + (size_t)i * 8);
            for (UINT32 k = 0; k < cnt && si < count; k++, si++) {
                t->pts_ms[si] = t->timescale ? (UINT32)(acc * 1000 / t->timescale) : 0;
                acc += delta;
            }
        }
    }
    return true;
}

/* The duration in ms of decoded audio (for the seek bar) */
static UINT32 pcm_dur_ms(const MediaInfo *m)
{
    return m->rate ? (UINT32)((UINT64)m->frames * 1000 / m->rate) : m->dur_ms;
}

/* The audio track of an MP4 -> the PCM sink; false: no usable audio */
static bool mp4_audio(MediaInfo *m, const UINT8 *d, Trak *a, PcmSink *sink)
{
    if (a->codec == FCC('.', 'm', 'p', '3') || a->codec == FCC('m', 'p', '3', ' ') ||
        (a->codec == FCC('m', 'p', '4', 'a') && (a->mp3_object == 0x6A || a->mp3_object == 0x6B))) {
        /* the samples are one MP3 byte stream, possibly split mid-frame */
        UINT64 total = 0;
        for (int i = 0; i < a->nsamp; i++) total += a->sizes[i];
        if (!total || total > (64ull << 20)) return false;
        UINT8 *buf = kmalloc((size_t)total);
        if (!buf) return false;
        UINT64 o = 0;
        for (int i = 0; i < a->nsamp; i++) {
            if (a->offs[i] + a->sizes[i] > m->size) { kfree(buf); return false; }
            memcpy(buf + o, d + a->offs[i], a->sizes[i]);
            o += a->sizes[i];
        }
        bool ok = mp3_decode_range(m, buf, (UINT32)total, sink);
        kfree(buf);
        if (ok) {
            char inf[sizeof(m->info)];
            strcpy(inf, m->info);
            ksnprintf(m->info, sizeof(m->info), "MP4 - %s (audio)", inf);
        }
        return ok;
    }
    if (a->codec == FCC('s', 'o', 'w', 't') || a->codec == FCC('t', 'w', 'o', 's')) {
        bool be = a->codec == FCC('s', 'o', 'w', 't');
        int bits = a->sbits ? a->sbits : 16, ch = a->channels ? a->channels : 2;
        if ((bits != 16 && bits != 24 && bits != 32) || !a->srate) return false;
        int bps = bits / 8, block = ch * bps;
        INT16 tmp[2];
        for (int i = 0; i < a->nsamp; i++) {
            const UINT8 *s = d + a->offs[i];
            if (a->offs[i] + a->sizes[i] > m->size) return false;
            for (UINT32 o = 0; o + (UINT32)block <= a->sizes[i]; o += block) {
                for (int c = 0; c < 2; c++) {
                    const UINT8 *q = s + o + (c < ch ? c : 0) * bps;
                    INT32 v;
                    if (bits == 16)      v = be ? (INT16)be16(q) : (INT16)rd16(q);
                    else if (bits == 24) { UINT32 u = be ? (q[0] << 16) | (q[1] << 8) | q[2]
                                                         : q[0] | (q[1] << 8) | ((UINT32)q[2] << 16);
                                           if (u & 0x800000) u |= 0xFF000000u; v = (INT32)u >> 8; }
                    else                 v = (INT32)(be ? be32(q) : rd32(q)) >> 16;
                    tmp[c] = (INT16)v;
                }
                if (!sink_put(sink, tmp, 1)) return sink->frames > 0;
            }
        }
        m->rate = a->srate;
        ksnprintf(m->info, sizeof(m->info), "MP4 - PCM %u.%u kHz %s (audio)",
                  (unsigned)a->srate / 1000, ((unsigned)a->srate % 1000) / 100,
                  ch > 1 ? "stereo" : "mono");
        return sink->frames > 0;
    }
    return false;                       /* AAC and friends: not decoded */
}

static void mp4_load(MediaInfo *m, const UINT8 *d, UINT32 n)
{
    Range moov;
    if (!box_find(d, (Range){ 0, n }, FCC('m', 'o', 'o', 'v'), &moov)) {
        strcpy(m->err, "This MP4 has no movie box (moov) - it cannot be played.");
        return;
    }
    Trak vt, at;
    bool have_v = false, have_a = false;
    UINT64 pos = moov.start;
    UINT32 type; Range tr;
    while (box_next(d, moov.end, &pos, &type, &tr)) {
        if (type != FCC('t', 'r', 'a', 'k')) continue;
        Trak t;
        if (!trak_parse(d, tr, &t)) continue;
        if (t.kind == 'v' && !have_v) { vt = t; have_v = true; }
        else if (t.kind == 'a' && !have_a) { at = t; have_a = true; }
        else trak_free(&t);
    }

    PcmSink sink = { 0 };
    bool audio_ok = false;
    if (have_a) {
        audio_ok = mp4_audio(m, d, &at, &sink);
        if (!audio_ok && at.codec == FCC('m', 'p', '4', 'a'))
            kprintf("[PLAYER] %s: AAC audio is not supported yet\n", m->name);
    }
    /* An AAC track we cannot decode (an 'mp4a' that is not MP3):
     * named in the info line when the video still plays. */
    bool aac = have_a && !audio_ok && at.codec == FCC('m', 'p', '4', 'a') &&
               at.mp3_object != 0x6A && at.mp3_object != 0x6B;
    if (audio_ok) {
        m->pcm = sink.buf; m->frames = sink.frames; m->trunc = sink.trunc;
    } else {
        kfree(sink.buf);
    }

    if (have_v) {
        m->vw = vt.width; m->vh = vt.height;
        UINT32 c = vt.codec;
        if (c == FCC('j', 'p', 'e', 'g') || c == FCC('M', 'J', 'P', 'G') ||
            c == FCC('m', 'j', 'p', 'g') || c == FCC('a', 'v', 'i', '1')) {
            m->vcodec = VC_MJPEG;
        } else if (c == FCC('m', 'p', '4', 'v')) {
            /* ffmpeg writes JPEG frames under an 'mp4v' entry: sniff SOI */
            if (vt.nsamp && vt.offs[0] + 2 <= n &&
                d[vt.offs[0]] == 0xFF && d[vt.offs[0] + 1] == 0xD8)
                m->vcodec = VC_MJPEG;
            else {
                m->vcodec = VC_UNSUP;
                strcpy(m->err, "MPEG-4 Part 2 video is not supported yet.");
            }
        } else if (c == FCC('a', 'v', 'c', '1')) {
            if (vt.sps && vt.pps) {
                /* h264bsd's parser has no High-profile SPS block and its
                 * MB layer no 8x8 transform, so the High family cannot
                 * decode at all: say exactly that instead of failing
                 * mysteriously mid-stream (v5 audit) */
                int prof = vt.sps_len >= 2 ? vt.sps[1] : 0;
                if (prof == 100 || prof == 110 || prof == 122 || prof == 244 ||
                    prof == 44 || prof == 83 || prof == 86 || prof == 118 ||
                    prof == 128 || prof == 138 || prof == 139 || prof == 134 ||
                    prof == 135) {
                    m->vcodec = VC_UNSUP;
                    strcpy(m->err, "H.264 High profile is not supported yet - "
                                   "the decoder handles Baseline and Main.");
                } else {
                    m->vcodec = VC_H264;
                    m->sps = vt.sps; m->pps = vt.pps;      /* adopted */
                    m->sps_len = vt.sps_len; m->pps_len = vt.pps_len;
                    m->nal_len = vt.nal_len;
                    vt.sps = NULL; vt.pps = NULL;
                }
            } else {
                m->vcodec = VC_UNSUP;
                strcpy(m->err, "This H.264 video's configuration (avcC) "
                               "could not be read.");
            }
        } else {
            m->vcodec = VC_UNSUP;
            ksnprintf(m->err, sizeof(m->err), "Video codec '%c%c%c%c' is not supported yet.",
                      (char)(c >> 24), (char)(c >> 16), (char)(c >> 8), (char)c);
        }
        if (m->vcodec == VC_MJPEG || m->vcodec == VC_H264) {
            m->vsamp = kmalloc(sizeof(MSample) * vt.nsamp);
            if (m->vsamp) {
                m->nvsamp = vt.nsamp;
                for (int i = 0; i < vt.nsamp; i++) {
                    m->vsamp[i].off = vt.offs[i];
                    m->vsamp[i].size = vt.sizes[i];
                    m->vsamp[i].pts_ms = vt.pts_ms[i];
                }
                if (vt.nsamp > 1)
                    m->dur_ms = vt.pts_ms[vt.nsamp - 1] + (vt.pts_ms[1] - vt.pts_ms[0]);
                char inf[sizeof(m->info)];
                ksnprintf(inf, sizeof(inf), "MP4 - %s %dx%d",
                          m->vcodec == VC_H264 ? "H.264" : "MJPEG",
                          vt.width, vt.height);
                if (audio_ok) {
                    char both[sizeof(m->info)];
                    ksnprintf(both, sizeof(both), "%s + %s", inf, m->info);
                    strcpy(m->info, both);
                } else if (aac) {
                    /* the video plays; the info line must say the
                     * sound is AAC and unsupported, not imply a
                     * silent file */
                    char both[sizeof(m->info)];
                    ksnprintf(both, sizeof(both), "%s (AAC audio not supported)",
                              inf);
                    strcpy(m->info, both);
                } else {
                    strcpy(m->info, inf);
                }
            } else {
                m->vcodec = VC_UNSUP;
                strcpy(m->err, "Not enough memory for the video track.");
            }
        }
        trak_free(&vt);
    }
    if (audio_ok && m->vcodec == VC_UNSUP && m->err[0]) {
        /* the picture cannot be shown, but the sound can still play */
        char inf[sizeof(m->info)];
        ksnprintf(inf, sizeof(inf), "%s (video not supported)", m->info);
        strcpy(m->info, inf);
        m->err[0] = '\0';
    }
    bool aac_only = aac;
    if (have_a) trak_free(&at);

    if (!audio_ok && m->vcodec != VC_MJPEG && m->vcodec != VC_H264) {
        if (aac_only && (!have_v || m->vcodec == VC_NONE))
            strcpy(m->err, "AAC audio is not supported yet.");
        if (!m->err[0]) strcpy(m->err, "Nothing in this MP4 can be played yet.");
        kfree(m->pcm); m->pcm = NULL; m->frames = 0;
        return;
    }
    if (!audio_ok) kprintf("[PLAYER] %s: playing video without sound\n", m->name);
    if (m->frames) m->dur_ms = pcm_dur_ms(m);
}

/* ------------------------------------------------------------------ */
/* The decode worker                                                   */
/* ------------------------------------------------------------------ */
static void mp_job_free(MpJob *j)
{
    kfree(j->mi.pcm);
    kfree(j->mi.vsamp);
    kfree(j->mi.sps);
    kfree(j->mi.pps);
    kfree(j->data);
    kfree(j);
}

/* Let go of a job: if it is still running, claim the cancel transition
 * and the worker frees it; if it already finished, free it here. */
static void mp_job_detach(Player *p)
{
    MpJob *j = p->job;
    if (!j) return;
    p->job = NULL;
    if (__sync_bool_compare_and_swap(&j->state, 0, 3)) return;
    mp_job_free(j);
}

static void mp_decode_thread(void *arg)
{
    MpJob *j = arg;
    MediaInfo *m = &j->mi;
    PcmSink sink = { 0 };
    if (j->kind == 1) {
        if (wav_decode(m, j->data, m->size, &sink)) {
            m->pcm = sink.buf; m->frames = sink.frames; m->trunc = sink.trunc;
            m->dur_ms = pcm_dur_ms(m);
        } else {
            kfree(sink.buf);
            if (!m->err[0]) strcpy(m->err, "This WAV file cannot be decoded.");
        }
    } else if (j->kind == 2) {
        if (mp3_decode_range(m, j->data, m->size, &sink)) {
            m->pcm = sink.buf; m->frames = sink.frames; m->trunc = sink.trunc;
            m->dur_ms = pcm_dur_ms(m);
        } else {
            kfree(sink.buf);
            if (!m->err[0]) strcpy(m->err, "This MP3 file cannot be decoded.");
        }
    } else {
        mp4_load(m, j->data, m->size);
    }
    __asm__ volatile("" ::: "memory");
    if (!__sync_bool_compare_and_swap(&j->state, 0, 1))
        mp_job_free(j);                  /* cancelled: nobody else will */
}

/* ------------------------------------------------------------------ */
/* Loading                                                             */
/* ------------------------------------------------------------------ */
static void mp_video_quiesce(Player *p);

static void mp_stop_stream(Player *p)
{
    if (p->stream >= 0) { AudioClose(p->stream); p->stream = -1; }
    p->playing = false;
}

static void mp_clear(Player *p)
{
    mp_stop_stream(p);
    mp_video_quiesce(p);               /* the H.264 worker lets go first */
    kfree(p->pcm); p->pcm = NULL; p->frames = 0; p->rate = 0; p->pcm_trunc = false;
    kfree(p->vsamp); p->vsamp = NULL; p->nvsamp = 0;
    kfree(p->px); p->px = NULL; p->pxw = p->pxh = 0; p->shown = -1;
    kfree(p->sps); p->sps = NULL; kfree(p->pps); p->pps = NULL;
    p->sps_len = p->pps_len = 0; p->nal_len = 0;
    p->h264_req = -1; p->h264_stage_idx = -1; p->h264_err = false;
    p->vcodec = VC_NONE; p->vw = p->vh = 0; p->dur_ms = 0;
    p->anchor = p->fed = 0; p->vid_anchor_ms = 0;
    p->info[0] = '\0'; p->err[0] = '\0';
}

static void mp_load(WND *w, Player *p, RamNode *f)
{
    AppPhaseNote("player-load", f ? f->name : "");
    mp_clear(p);
    mp_job_detach(p);
    if (p->file) RamfsUnref(p->file);
    p->file = f;
    if (!f) { WmSetTitle(w, "Media Player"); return; }
    RamfsRef(f);
    char t[WM_TITLE_MAX];
    ksnprintf(t, sizeof(t), "%s - Media Player", f->name);
    WmSetTitle(w, t);
    if (f->parent && f->parent != p->dir) {
        RamfsUnref(p->dir);
        p->dir = f->parent;
        RamfsRef(p->dir);
    }
    if (!RamfsLoad(f)) { strcpy(p->err, "The file could not be read."); return; }
    if (f->size > (256u << 20)) { strcpy(p->err, "This file is too large to play."); return; }

    MpJob *j = kzalloc(sizeof(MpJob));
    if (!j) { strcpy(p->err, "Not enough memory."); return; }
    j->data = kmalloc(f->size ? f->size : 1);
    if (!j->data) { kfree(j); strcpy(p->err, "Not enough memory."); return; }
    memcpy(j->data, f->data, f->size);
    strcpy(j->name, f->name);
    j->kind = ends_ci(f->name, ".wav") ? 1 : ends_ci(f->name, ".mp3") ? 2 : 3;
    j->mi.data = j->data;
    j->mi.size = f->size;
    j->mi.name = j->name;
    p->job = j;
    strcpy(p->info, "Loading...");
    if (!sched_create_thread_ex("mp-decode", mp_decode_thread, j, PRIO_SERVICE, 256 * 1024)) {
        p->job = NULL;
        mp_job_free(j);
        strcpy(p->err, "The decoder could not start.");
    }
}

/* ------------------------------------------------------------------ */
/* Playback                                                            */
/* ------------------------------------------------------------------ */
static UINT32 mp_pos_frames(Player *p)
{
    if (p->stream >= 0) {
        AudioStatus st;
        if (AudioGetStatus(p->stream, &st)) {
            UINT64 pos = (UINT64)p->anchor + st.played;
            return pos > p->frames ? p->frames : (UINT32)pos;
        }
    }
    return p->anchor;
}

static UINT32 mp_pos_ms(Player *p)
{
    if (p->frames) return p->rate ? (UINT32)((UINT64)mp_pos_frames(p) * 1000 / p->rate) : 0;
    if (p->playing) {
        UINT64 ms = (UINT64)p->vid_anchor_ms + (sched_ticks() - p->vid_t0) * 10;
        return ms > p->dur_ms ? p->dur_ms : (UINT32)ms;
    }
    return p->vid_anchor_ms;
}

static void mp_seek(Player *p, UINT32 frame)
{
    if (frame > p->frames) frame = p->frames;
    if (p->stream >= 0) {
        AudioFlush(p->stream);
        AudioRun(p->stream, p->playing);
    }
    p->anchor = frame;
    p->fed = frame;
    p->shown = -2;                       /* force a video frame refresh */
    kprintf("[PLAYER] seek to %u/%u frames\n", frame, p->frames);
}

static void mp_pause(Player *p);

static void mp_play(WND *w, Player *p)
{
    (void)w;
    if (!p->file || p->err[0] || p->playing || p->job) return;
    if (!p->frames && p->vcodec != VC_MJPEG && p->vcodec != VC_H264) return;
    if (p->frames) {
        if (mp_pos_frames(p) >= p->frames) mp_seek(p, 0);
        if (p->stream < 0) {
            p->stream = AudioOpen(0, false);
            if (p->stream >= 0) AudioSetRate(p->stream, p->rate);
            if (!AudioPresent())
                kprintf("[PLAYER] no audio output device - playing silently\n");
        }
        if (p->stream >= 0) AudioRun(p->stream, true);
    } else {
        if (mp_pos_ms(p) >= p->dur_ms) p->vid_anchor_ms = 0;
        p->vid_t0 = sched_ticks();
    }
    p->playing = true;
    p->log_sec = 0xFFFFFFFF;
    kprintf("[PLAYER] playing %s at %u ms\n", p->file->name, mp_pos_ms(p));
    AppPhaseNote("player-play", p->file->name);
}

/* Playback reached the end: rest, let go of the audio stream (a later
 * Play reopens it) and mark the phase */
static void mp_finished(Player *p)
{
    mp_pause(p);
    mp_stop_stream(p);
    kprintf("[PLAYER] finished %s\n", p->file->name);
    AppPhaseNote("player-finished", p->file->name);
}

static void mp_pause(Player *p)
{
    if (!p->playing) return;
    if (p->stream >= 0) AudioRun(p->stream, false);
    if (!p->frames) p->vid_anchor_ms = mp_pos_ms(p);
    p->playing = false;
    kprintf("[PLAYER] paused at %u ms\n", mp_pos_ms(p));
}

static void mp_toggle(WND *w, Player *p)
{
    if (p->playing) mp_pause(p); else mp_play(w, p);
}

static RamNode *mp_step(Player *p, int dir)
{
    if (!p->file || !p->file->parent) return NULL;
    RamNode *list[256];
    int n = 0, cur = -1;
    for (RamNode *c = p->file->parent->child; c && n < 256; c = c->next)
        if (is_media(c)) {
            if (c == p->file) cur = n;
            list[n++] = c;
        }
    if (n < 2 || cur < 0) return NULL;
    return list[(cur + dir + n) % n];
}

/* ------------------------------------------------------------------ */
/* H.264 decode service (the "mp-video" worker thread)                 */
/* ------------------------------------------------------------------ */

/* Bump the generation and wait until the worker is out of its decode
 * burst (it checks the generation between access units, so this is
 * quick); the caller may then free what the worker reads (the sample
 * table, the parameter sets). */
static void mp_video_quiesce(Player *p)
{
    p->h264_gen++;
    p->h264_req = -1;
    for (int i = 0; i < 300 && p->h264_active; i++)
        sched_sleep_until(NULL, sched_ticks() + 1);
}

static void mp_video_thread(void *arg)
{
    Player *p = arg;
    H264Dec *dec = NULL;
    int gen = -1, next = 0, out = 0;
    p->video_up = true;
    while (!p->video_dead) {
        if (gen != p->h264_gen || p->vcodec != VC_H264 || !p->vsamp || !p->file) {
            /* a new file (or none): drop the decoder and the counters */
            if (dec) { H264DecClose(dec); dec = NULL; }
            gen = p->h264_gen;
            next = 0; out = 0;
            p->h264_stage_idx = -1;
            p->h264_active = false;
            sched_sleep_until(NULL, sched_ticks() + 2);
            continue;
        }
        int req = p->h264_req;
        if (req < 0) {
            p->h264_active = false;
            sched_sleep_until(NULL, sched_ticks() + 2);
            continue;
        }
        if (req < out - 1) {
            /* the wanted picture is already behind the decoder (a
             * seek back): restart the stream from the first sample */
            if (dec) H264DecReset(dec);
            next = 0; out = 0;
            p->h264_stage_idx = -1;
            continue;
        }
        if (req < out || next >= p->nvsamp) {
            /* the staging picture already covers the request, or the
             * stream is exhausted: idle */
            p->h264_active = false;
            sched_sleep_until(NULL, sched_ticks() + 2);
            continue;
        }
        /* a bounded decode burst toward the requested picture */
        p->h264_active = true;
        if (!dec) {
            dec = H264DecOpen(p->sps, p->sps_len, p->pps, p->pps_len,
                              p->nal_len);
            if (!dec) {
                kprintf("[PLAYER] %s: the H.264 decoder could not start\n",
                        p->file ? p->file->name : "?");
                p->h264_err = true;
                p->h264_req = -1;
                p->h264_active = false;
                continue;
            }
        }
        for (int burst = 0; burst < 30 && out <= req && next < p->nvsamp &&
             gen == p->h264_gen && !p->video_dead; burst++) {
            MSample *s = &p->vsamp[next++];
            if (!p->file->data || s->off + s->size > p->file->size) continue;
            int n = H264DecFeed(dec, (const UINT8 *)p->file->data + s->off,
                                s->size);
            if (n < 0) {
                kprintf("[PLAYER] %s: H.264 decode failed at sample %d\n",
                        p->file->name, next - 1);
                p->h264_err = true;
                break;
            }
            if (!n) continue;
            out += n;
            /* stage the newest picture in the unpublished buffer */
            int t = 1 - p->h264_stage_pub;
            UINT32 cap = H264DecMaxPixels(dec);
            if (cap > p->h264_stage_cap[t]) {
                UINT32 *nb = kmalloc((size_t)cap * sizeof(UINT32));
                if (!nb) break;
                while (p->h264_copying)      /* the window may still be */
                    sched_sleep_until(NULL, sched_ticks() + 1);  /* copying */
                kfree(p->h264_stage[t]);
                p->h264_stage[t] = nb;
                p->h264_stage_cap[t] = cap;
            }
            int w = 0, h = 0;
            bool took = p->h264_stage[t] &&
                H264DecTake(dec, p->h264_stage[t], p->h264_stage_cap[t], &w, &h);
            if (!took && p->h264_stage[t] && w > 0 && h > 0) {
                /* the staging buffer is too small: grow it and retry */
                UINT32 *nb = kmalloc((size_t)w * h * sizeof(UINT32));
                if (nb) {
                    while (p->h264_copying)
                        sched_sleep_until(NULL, sched_ticks() + 1);
                    kfree(p->h264_stage[t]);
                    p->h264_stage[t] = nb;
                    p->h264_stage_cap[t] = (UINT32)w * (UINT32)h;
                    took = H264DecTake(dec, p->h264_stage[t],
                                        p->h264_stage_cap[t], &w, &h);
                }
            }
            if (took) {
                p->h264_stage_w = w;
                p->h264_stage_h = h;
                p->h264_stage_pub = t;
                __asm__ volatile("" ::: "memory");
                p->h264_stage_idx = out - 1;
            }
        }
        p->h264_active = false;
        if (p->h264_err) p->h264_req = -1;
        sched_sleep_until(NULL, sched_ticks() + 1);
    }
    if (dec) H264DecClose(dec);
    kfree(p->h264_stage[0]);
    kfree(p->h264_stage[1]);
    p->h264_stage[0] = p->h264_stage[1] = NULL;
    p->video_up = false;
    sched_exit_current();
}

static void mp_video_start(Player *p)
{
    if (p->video_started || p->video_dead) return;
    p->video_started = true;
    if (!sched_create_thread_ex("mp-video", mp_video_thread, p,
                                PRIO_SERVICE, 256 * 1024))
        p->h264_err = true;
}

/* Window side: ask the worker for the picture at display index
 * @target and adopt the staging picture once it covers the target.
 * (Display indexes count pictures in presentation order; with
 * B-frames that is not the sample order, so the caller computes the
 * target from the pts table, not from the sample index.) */
static bool mp_h264_frame(Player *p, int target)
{
    if (p->shown == -2) p->shown = -1;         /* a seek: re-adopt */
    if (target < 0) target = 0;
    if (target >= p->nvsamp) target = p->nvsamp - 1;
    int staged = p->h264_stage_idx;
    int pub = p->h264_stage_pub;
    if (staged >= target && staged != p->shown && p->h264_stage[pub]) {
        int w = p->h264_stage_w, h = p->h264_stage_h;
        if (w > 0 && h > 0) {
            UINT32 *px = kmalloc((size_t)w * h * sizeof(UINT32));
            if (px) {
                p->h264_copying = true;
                memcpy(px, p->h264_stage[pub],
                       (size_t)w * h * sizeof(UINT32));
                p->h264_copying = false;
                kfree(p->px);
                p->px = px; p->pxw = w; p->pxh = h;
                p->shown = staged;
                return true;
            }
        }
    }
    if (staged < target || p->shown == -1) p->h264_req = target;
    return false;
}

static bool mp_show_frame(Player *p, int idx)
{
    if (idx == p->shown || idx < 0 || idx >= p->nvsamp) return p->shown == idx;
    MSample *s = &p->vsamp[idx];
    if (s->off + s->size > p->file->size) return false;
    int w = 0, h = 0, comp = 0;
    unsigned char *rgb = stbi_load_from_memory((const UINT8 *)p->file->data + s->off,
                                               (int)s->size, &w, &h, &comp, 3);
    if (!rgb) {
        kprintf("[PLAYER] frame %d: JPEG decode failed\n", idx);
        return false;
    }
    UINT32 *px = kmalloc((size_t)w * h * sizeof(UINT32));
    if (!px) { stbi_image_free(rgb); return false; }
    for (int i = 0; i < w * h; i++)
        px[i] = 0xFF000000u | ((UINT32)rgb[3 * i] << 16) | ((UINT32)rgb[3 * i + 1] << 8) | rgb[3 * i + 2];
    stbi_image_free(rgb);
    kfree(p->px);
    p->px = px; p->pxw = w; p->pxh = h;
    p->shown = idx;
    return true;
}

/* Adopt a finished decode: move its results into the window and start
 * playing, as opening a song anywhere else does */
static bool mp_job_poll(WND *w, Player *p)
{
    MpJob *j = p->job;
    if (!j || j->state != 1) return false;
    p->job = NULL;
    MediaInfo *m = &j->mi;
    if (m->err[0]) {
        strcpy(p->err, m->err);
        p->info[0] = '\0';                   /* not "Loading..." any more */
        kprintf("[PLAYER] %s: %s\n", p->file ? p->file->name : "?", p->err);
    } else {
        p->pcm = m->pcm; p->frames = m->frames; p->rate = m->rate; p->pcm_trunc = m->trunc;
        p->vcodec = m->vcodec; p->vw = m->vw; p->vh = m->vh;
        p->vsamp = m->vsamp; p->nvsamp = m->nvsamp; p->dur_ms = m->dur_ms;
        p->sps = m->sps; p->pps = m->pps;
        p->sps_len = m->sps_len; p->pps_len = m->pps_len; p->nal_len = m->nal_len;
        strcpy(p->info, m->info);
        m->pcm = NULL; m->vsamp = NULL;      /* adopted */
        m->sps = NULL; m->pps = NULL;
        if (p->vcodec == VC_H264) {          /* start the decode service */
            p->h264_req = -1;
            p->h264_stage_idx = -1;
            p->h264_err = false;
            p->h264_gen++;
            mp_video_start(p);
        }
        kprintf("[PLAYER] %s: %s, %u frames at %u Hz%s\n", p->file->name, p->info,
                p->frames, p->rate, p->pcm_trunc ? " (first part only)" : "");
        mp_play(w, p);
    }
    mp_job_free(j);
    return true;
}

static bool mp_tick(WND *w)
{
    Player *p = w->user;
    if (!p->file) return false;
    bool dirty = mp_job_poll(w, p);
    if (p->err[0]) return dirty;

    if (p->playing && p->stream >= 0) {
        /* keep the stream fed */
        AudioStatus st;
        if (AudioGetStatus(p->stream, &st)) {
            while (p->fed < p->frames) {
                UINT32 want = p->frames - p->fed;
                if (want > 8192) want = 8192;
                UINT32 got = AudioWrite(p->stream, p->pcm + (size_t)p->fed * 2, want);
                p->fed += got;
                if (got < want) break;
            }
            if (p->fed >= p->frames && st.played >= p->frames - p->anchor) {
                p->anchor = p->frames;
                mp_finished(p);
                p->anchor = p->frames;      /* rest at the end */
                dirty = true;
            }
            UINT32 sec = mp_pos_ms(p) / 1000;
            if (sec != p->log_sec && sec % 2 == 0) {
                p->log_sec = sec;
                kprintf("[PLAYER] t=%us played=%u/%u frames queued=%u\n",
                        sec, mp_pos_frames(p), p->frames, st.queued);
            }
        }
    }
    if (p->playing && !p->frames && p->dur_ms && mp_pos_ms(p) >= p->dur_ms) {
        p->vid_anchor_ms = p->dur_ms;
        mp_finished(p);
        dirty = true;
    }

    /* video: show the frame whose time has come */
    if (p->vsamp && p->nvsamp) {
        UINT32 ms = mp_pos_ms(p);
        if (p->vcodec == VC_H264) {
            /* H.264 pictures come out of the decoder in display
             * order, so the target is a display index: how many
             * samples are due by now, minus one.  (The pts walk below
             * assumes sample order == display order, which B-frames
             * break.) */
            int target = -1;
            for (int i = 0; i < p->nvsamp; i++)
                if (p->vsamp[i].pts_ms <= ms) target++;
            if (mp_h264_frame(p, target)) dirty = true;
            if (p->h264_err && p->shown < 0 && !p->err[0])
                strcpy(p->err, "H.264 decoding failed for this file.");
        } else {
            int idx = 0;
            while (idx + 1 < p->nvsamp && p->vsamp[idx + 1].pts_ms <= ms) idx++;
            if (mp_show_frame(p, idx)) dirty = true;
        }
    }

    /* the seek bar and clock move while playing */
    static UINT32 last_ms;
    UINT32 ms = mp_pos_ms(p);
    if (p->playing && (ms / 100) != (last_ms / 100)) dirty = true;
    last_ms = ms;
    return dirty;
}

/* ------------------------------------------------------------------ */
/* The window                                                          */
/* ------------------------------------------------------------------ */
static GdiRect r_back(GdiRect c)  { (void)c; return RECT(0, 4, 118, 32); }
static GdiRect r_video(GdiRect c) { return RECT(16, TB_H, c.w - 32, VID_H); }
static GdiRect r_seek(GdiRect c)  { return RECT(16, SEEK_Y, c.w - 32, SEEK_H); }
static GdiRect r_prev(GdiRect c)  { (void)c; return RECT(16, BTN_Y, 64, BTN_H); }
static GdiRect r_play(GdiRect c)  { (void)c; return RECT(88, BTN_Y, 88, BTN_H); }
static GdiRect r_stop(GdiRect c)  { (void)c; return RECT(184, BTN_Y, 64, BTN_H); }
static GdiRect r_next(GdiRect c)  { (void)c; return RECT(256, BTN_Y, 64, BTN_H); }
static GdiRect r_vol(GdiRect c)   { return RECT(c.w - 190, BTN_Y + 10, 120, 14); }

static void fmt_time(char *buf, size_t n, UINT32 ms)
{
    UINT32 s = ms / 1000;
    ksnprintf(buf, n, "%u:%02u", s / 60, s % 60);
}

static void mp_paint(WND *w)
{
    Player *p = w->user;
    GdiRect c = WmClientRect(w);
    if (!p->file) {
        GdiTextBold(c.x + 16, c.y + 12, "Open a media file", UI_TEXT);
        char path[160];
        RamfsPath(p->dir, path, sizeof(path));
        GdiTextT(c.x + 16, c.y + 32, path, UI_TEXT2);
        int y = TB_H + 14, rows = 0;
        for (RamNode *f = p->dir ? p->dir->child : NULL; f; f = f->next) {
            if (!is_media(f)) continue;
            if (y + ROW_H > c.h - 8) break;
            GdiRoundRect(RECT(c.x + 8, c.y + y, c.w - 16, ROW_H - 4), 8, UI_CARD, UI_LINE);
            GdiTextT(c.x + 20, c.y + y + 5, f->name, UI_TEXT);
            const char *kind = ends_ci(f->name, ".wav") ? "WAV audio" :
                               ends_ci(f->name, ".mp3") ? "MP3 audio" : "MP4 video";
            GdiTextT(c.x + c.w - 24 - GdiTextW(kind), c.y + y + 5, kind, UI_TEXT2);
            y += ROW_H;
            rows++;
        }
        if (!rows)
            GdiTextT(c.x + 16, c.y + TB_H + 14, "No media files in this folder. Sample songs are in C:\\Media.",
                     UI_TEXT2);
        return;
    }

    /* toolbar */
    UiButton(RECT(c.x + r_back(c).x, c.y + r_back(c).y, r_back(c).w, r_back(c).h), "All files", false);
    GdiTextBold(c.x + 130, c.y + 12, p->file->name, UI_TEXT);
    if (p->info[0])
        GdiTextT(c.x + c.w - 16 - GdiTextW(p->info), c.y + 12, p->info, UI_TEXT2);

    /* video / cover area */
    GdiRect v = r_video(c);
    GdiFillRect(RECT(c.x + v.x, c.y + v.y, v.w, v.h), GDI_C(0x0A, 0x0A, 0x10));
    if (p->job) {
        GdiTextCenter(c.x + v.x, c.y + v.y + v.h / 2 - 8, v.w, "Loading...", GDI_WHITE);
    } else if (p->px) {
        int dw = v.w, dh = dw * p->pxh / p->pxw;
        if (dh > v.h) { dh = v.h; dw = dh * p->pxw / p->pxh; }
        GdiDrawImage(RECT(c.x + v.x + (v.w - dw) / 2, c.y + v.y + (v.h - dh) / 2, dw, dh),
                     p->px, p->pxw, p->pxh);
    } else if (p->vcodec == VC_MJPEG || p->vcodec == VC_H264) {
        GdiTextCenter(c.x + v.x, c.y + v.y + v.h / 2 - 8, v.w, "...", GDI_WHITE);
    } else {
        AppDrawGlyph(GL_SPEAKER, c.x + v.x + v.w / 2 - 32, c.y + v.y + v.h / 2 - 48, 64, UI_ACCENT);
        GdiTextCenter(c.x + v.x, c.y + v.y + v.h / 2 + 28, v.w, p->file->name, GDI_WHITE);
    }

    /* seek bar */
    GdiRect s = r_seek(c);
    UINT32 pos = mp_pos_ms(p), dur = p->dur_ms;
    GdiRoundRect(RECT(c.x + s.x, c.y + s.y + 5, s.w, 8), 4, UI_LINE, UI_LINE);
    if (dur) {
        int fw = (int)((UINT64)s.w * pos / dur);
        if (fw > 0) GdiRoundRect(RECT(c.x + s.x, c.y + s.y + 5, fw, 8), 4, UI_ACCENT, UI_ACCENT);
        GdiFillCircle(c.x + s.x + fw, c.y + s.y + 9, 7, UI_ACCENT);
    }

    /* controls */
    UiButton(RECT(c.x + r_prev(c).x, c.y + BTN_Y, r_prev(c).w, BTN_H), "Prev", false);
    UiButton(RECT(c.x + r_play(c).x, c.y + BTN_Y, r_play(c).w, BTN_H),
             p->playing ? "Pause" : "Play", true);
    UiButton(RECT(c.x + r_stop(c).x, c.y + BTN_Y, r_stop(c).w, BTN_H), "Stop", false);
    UiButton(RECT(c.x + r_next(c).x, c.y + BTN_Y, r_next(c).w, BTN_H), "Next", false);
    char tb[32], tt[48], tp[16];
    fmt_time(tb, sizeof(tb), pos);
    fmt_time(tp, sizeof(tp), dur);
    ksnprintf(tt, sizeof(tt), "%s / %s", tb, tp);
    GdiTextT(c.x + 336, c.y + BTN_Y + 9, tt, UI_TEXT);

    /* volume: the system (master) volume of the default output */
    AppDrawGlyph(GL_SPEAKER, c.x + c.w - 222, c.y + BTN_Y + 7, 20, UI_TEXT2);
    GdiRect vol = r_vol(c);
    GdiRoundRect(RECT(c.x + vol.x, c.y + vol.y, vol.w, vol.h), 6, UI_LINE, UI_LINE);
    if (p->volume > 0)
        GdiRoundRect(RECT(c.x + vol.x, c.y + vol.y, vol.w * p->volume / 100, vol.h), 6,
                     UI_ACCENT, UI_ACCENT);
    char vb[8];
    ksnprintf(vb, sizeof(vb), "%d%%", p->volume);
    GdiTextT(c.x + c.w - 58, c.y + BTN_Y + 9, vb, UI_TEXT2);

    /* status line */
    if (p->err[0]) {
        GdiTextT(c.x + 16, c.y + STAT_Y, p->err, GDI_C(0xE0, 0x6A, 0x6A));
    } else {
        char st[192];
        ksnprintf(st, sizeof(st), "%s%s%s", p->info,
                  p->pcm_trunc ? " - long file: playing the first part" : "",
                  p->frames && !AudioPresent() ? " - no audio device" : "");
        GdiTextT(c.x + 16, c.y + STAT_Y, st, UI_TEXT2);
    }
}

static void mp_seek_to(Player *p, GdiRect c, int x)
{
    GdiRect s = r_seek(c);
    int rel = x - s.x;
    if (rel < 0) rel = 0;
    if (rel > s.w) rel = s.w;
    if (!p->dur_ms) return;
    UINT32 ms = (UINT32)((UINT64)p->dur_ms * (UINT32)rel / (UINT32)s.w);
    if (p->frames) {
        mp_seek(p, p->rate ? (UINT32)((UINT64)ms * p->rate / 1000) : 0);
    } else {
        p->vid_anchor_ms = ms;
        p->vid_t0 = sched_ticks();
        p->shown = -2;
    }
}

static void mp_mouse(WND *w, WmMouseMsg msg, int x, int y)
{
    Player *p = w->user;
    GdiRect c = WmClientRect(w);
    c.x = 0; c.y = 0;                        /* mouse coordinates are client-relative */

    if (!p->file) {
        if (msg != WM_MOUSE_DOWN) return;
        int yy = TB_H + 14;
        for (RamNode *f = p->dir ? p->dir->child : NULL; f; f = f->next) {
            if (!is_media(f)) continue;
            if (UiHit(RECT(8, yy, c.w - 16, ROW_H - 4), x, y)) { mp_load(w, p, f); return; }
            yy += ROW_H;
        }
        return;
    }

    if (msg == WM_MOUSE_DOWN) {
        if (UiHit(r_back(c), x, y)) { mp_load(w, p, NULL); return; }
        if (UiHit(r_play(c), x, y)) { mp_toggle(w, p); return; }
        if (UiHit(r_stop(c), x, y)) {
            mp_pause(p);
            if (p->frames) mp_seek(p, 0);
            else { p->vid_anchor_ms = 0; p->vid_t0 = sched_ticks(); p->shown = -2; }
            return;
        }
        if (UiHit(r_prev(c), x, y)) { RamNode *n = mp_step(p, -1); if (n) mp_load(w, p, n); return; }
        if (UiHit(r_next(c), x, y)) { RamNode *n = mp_step(p, 1); if (n) mp_load(w, p, n); return; }
        if (UiHit(r_seek(c), x, y)) { p->seek_drag = true; mp_seek_to(p, c, x); return; }
        if (UiHit(r_vol(c), x, y)) {
            GdiRect vol = r_vol(c);
            int rel = x - vol.x;
            if (rel < 0) rel = 0;
            if (rel > vol.w) rel = vol.w;
            p->volume = rel * 100 / vol.w;
            UINT32 v = (UINT32)p->volume * 65536 / 100;
            AudioSetMaster(false, 0, v, v, false);
            kprintf("[PLAYER] volume %d%%\n", p->volume);
            return;
        }
    } else if (msg == WM_MOUSE_MOVE && p->seek_drag) {
        mp_seek_to(p, c, x);
    } else if (msg == WM_MOUSE_UP) {
        p->seek_drag = false;
    }
}

static void mp_key(WND *w, const KeyEvent *k)
{
    Player *p = w->user;
    if (!k->pressed || !p->file) return;
    if (k->scancode == KEY_SPACE) { mp_toggle(w, p); return; }
    if (k->scancode == KEY_ESC) { mp_load(w, p, NULL); return; }
    if (k->scancode == KEY_LEFT || k->scancode == KEY_RIGHT) {
        INT32 d = k->scancode == KEY_LEFT ? -5000 : 5000;
        if (p->frames) {
            INT64 f = (INT64)mp_pos_frames(p) + (INT64)d * p->rate / 1000;
            mp_seek(p, f < 0 ? 0 : (UINT32)f);
        } else {
            INT64 ms = (INT64)mp_pos_ms(p) + d;
            p->vid_anchor_ms = ms < 0 ? 0 : (UINT32)ms;
            p->vid_t0 = sched_ticks();
            p->shown = -2;
        }
    }
}

static void mp_close(WND *w)
{
    Player *p = w->user;
    /* stop the H.264 worker before anything it reads is freed */
    p->video_dead = true;
    p->h264_gen++;
    p->h264_req = -1;
    for (int i = 0; i < 300 && p->video_up; i++)
        sched_sleep_until(NULL, sched_ticks() + 1);
    mp_job_detach(p);
    mp_clear(p);
    if (p->file) RamfsUnref(p->file);
    if (p->dir) RamfsUnref(p->dir);
    kfree(p);
    if (g_mp_wnd == w) { g_mp = NULL; g_mp_wnd = NULL; }
    kprintf("[PLAYER] window closed\n");
    AppPhaseNote("player-close", "");
}

void MediaPlayerOpen(RamNode *file)
{
    if (g_mp_wnd && g_mp) {
        WmSetActive(g_mp_wnd);
        if (file && file != g_mp->file) mp_load(g_mp_wnd, g_mp, file);
        return;
    }
    Player *p = kzalloc(sizeof(Player));
    if (!p) return;
    p->stream = -1;
    p->shown = -1;
    WND *w = AppCreateWindow(APP_MEDIAPLAYER, "Media Player", 720, 470, UI_BG);
    if (!w) { kfree(p); return; }
    w->user = p;
    w->on_paint = mp_paint;
    w->on_mouse = mp_mouse;
    w->on_key = mp_key;
    w->on_tick = mp_tick;
    w->on_close = mp_close;
    w->hover = true;
    g_mp = p;
    g_mp_wnd = w;

    RamNode *dir = file && file->parent ? file->parent : RamfsResolve(NULL, "\\Media");
    if (!dir) dir = RamfsResolve(NULL, "\\Documents");
    p->dir = dir;
    if (dir) RamfsRef(dir);
    UINT32 l = 0, r = 0;
    bool mute = false;
    p->volume = 100;
    if (AudioGetMaster(false, 0, &l, &r, &mute)) p->volume = (int)(l * 100 / 65536);
    if (file) mp_load(w, p, file);
    kprintf("[PLAYER] window opened\n");
    AppPhaseNote("player-open", file ? file->name : "");
}
