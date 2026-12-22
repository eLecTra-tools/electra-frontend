// vthumb.c - Small pictures of a video at given times, for the seek bar's preview (see vthumb.h)
#include "vthumb.h"
#include "vsource.h"

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/time.h>
#include <libswscale/swscale.h>

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CACHE 64             // exact pictures kept, by keyframe
#define BOARD 100            // the storyboard: pictures spread evenly over the video
#define BOARD_W 160          // ...this wide
#define BUCKET 2.0           // without an index: seconds a cached picture stands for
#define REST_NET 0.06        // a stream's request waits this long for a newer one (the pointer moving on)

typedef struct {
    long key;                // keyframe index (or time bucket without an index)
    double at;               // the time of the frame shown
    unsigned id;             // 0: empty
    unsigned char *rgba;
    int w, h;
    unsigned used;
} Entry;

struct VThumb {
    int width;
    pthread_t thread;
    bool started;
    atomic_bool abort_io;
    atomic_long want_key;    // the newest exact request still to read (-1 none): for the interrupt callback
    atomic_long job_key;     // the read in progress (-1 a storyboard picture, -2 none)
    atomic_bool job_cancellable;   // off while searching a reopened input (see picture)
    pthread_mutex_t lock;
    pthread_cond_t wake;
    // ---- protected by lock
    bool quit;
    VSource *src;            // the video the pictures are of (retained)
    VSource *idx;            // it with its keyframes: src itself, or with the list of its fragments; NULL
                             // until the worker has looked (without keyframes: opened again and searched)
    long want;               // the newest request (key), -1 none
    double want_since;
    Entry cache[CACHE];
    Entry board[BOARD];
    int board_next;          // storyboard pictures tried so far (in a spread-out order)
    bool board_on;           // previews are being looked at: fill the storyboard meanwhile
    unsigned clock, ids;
    // ---- worker thread only
    VSource *dec_src;        // what the decoder below is set up for
    AVCodecContext *dec;
    struct SwsContext *sws;
    AVFormatContext *fmt;    // without an index: the input opened again
    int vidx;
    VSource *fmt_src;
};

static double mono_s(void) { return av_gettime_relative() / 1e6; }

static int debug_video(void) {   // ELECTRA_DEBUG_VIDEO=1: how long previews take, on stderr
    static int on = -1;
    if (on < 0) on = getenv("ELECTRA_DEBUG_VIDEO") != NULL;
    return on;
}

static bool is_url(const char *path) {
    const char *p = strstr(path, "://");
    return p && strncmp(path, "file://", 7) != 0;
}

// FFmpeg polls this during reads: closing, or a read the pointer has left (an exact picture no longer
// wanted, or a storyboard picture while an exact one waits)
static int interrupt_cb(void *arg) {
    VThumb *t = arg;
    if (atomic_load(&t->abort_io)) return 1;
    if (!atomic_load(&t->job_cancellable)) return 0;
    long job = atomic_load(&t->job_key), want = atomic_load(&t->want_key);
    return job == -1 ? want >= 0 : job >= 0 && want >= 0 && want != job;
}

static void close_dec(VThumb *t) {
    avcodec_free_context(&t->dec);
    vsource_release(t->dec_src);
    t->dec_src = NULL;
}

static bool setup_dec(VThumb *t, VSource *src) {
    if (t->dec && t->dec_src == src) return true;
    close_dec(t);
    const AVCodec *codec = avcodec_find_decoder(src->par->codec_id);
    if (!codec || !(t->dec = avcodec_alloc_context3(codec))) return false;
    if (avcodec_parameters_to_context(t->dec, src->par) < 0) return false;
    t->dec->thread_count = 1;   // one picture at a time: no need to take cores from playback
    if (avcodec_open2(t->dec, codec, NULL) < 0) {
        avcodec_free_context(&t->dec);
        return false;
    }
    t->dec_src = vsource_retain(src);
    return true;
}

// Opens the input at bytes [pos, end): for a stream one request for just those (HTTP Range)
static AVIOContext *open_range(VThumb *t, const char *url, int64_t pos, int64_t end) {
    AVDictionary *o = NULL;
    bool net = is_url(url);
    if (net) {
        av_dict_set_int(&o, "offset", pos, 0);
        av_dict_set_int(&o, "end_offset", end, 0);
        av_dict_set(&o, "reconnect", "1", 0);
        av_dict_set(&o, "rw_timeout", "10000000", 0);
    }
    AVIOInterruptCB cb = { interrupt_cb, t };
    AVIOContext *io = NULL;
    int r = avio_open2(&io, url, AVIO_FLAG_READ, &cb, &o);
    av_dict_free(&o);
    if (r >= 0 && !net && avio_seek(io, pos, SEEK_SET) != pos) avio_closep(&io);
    return r < 0 ? NULL : io;
}

static int read_up_to(AVIOContext *io, uint8_t *buf, int size) {
    int got = 0;
    while (got < size) {
        int n = avio_read(io, buf + got, size - got);
        if (n <= 0) break;
        got += n;
    }
    return got;
}

/* ---- fragmented MP4: "sidx" lists the fragments, each a "moof" (its frames' sizes) and their data */

#define HEAD_BYTES (64 << 10)   // the start of the file, where the list of fragments is
#define MAX_MOOF (4 << 20)

// The box at p: its content in *body, its end in *end (NULL: not whole within limit)
static const uint8_t *box(const uint8_t *p, const uint8_t *limit, uint32_t *type, const uint8_t **body) {
    if (limit - p < 8) return NULL;
    uint64_t size = AV_RB32(p);
    int head = 8;
    if (size == 1 && limit - p >= 16) {
        size = AV_RB64(p + 8);
        head = 16;
    }
    *type = AV_RB32(p + 4);
    *body = p + head;
    return size < (uint64_t)head || size > (uint64_t)(limit - p) ? NULL : p + size;
}
#define BOX(a, b, c, d) ((uint32_t)(a) << 24 | (b) << 16 | (c) << 8 | (d))

// src with its fragments as the keyframes; NULL when it has no such list
static VSource *read_fragments(VThumb *t, const VSource *src) {
    uint8_t *buf = malloc(HEAD_BYTES);
    AVIOContext *io = buf ? open_range(t, src->url, 0, HEAD_BYTES) : NULL;
    int n = io ? read_up_to(io, buf, HEAD_BYTES) : 0;
    avio_closep(&io);
    const uint8_t *limit = buf + n, *body = NULL, *end = NULL;
    uint32_t type = 0;
    for (const uint8_t *p = buf; n && (end = box(p, limit, &type, &body)) && type != BOX('s', 'i', 'd', 'x'); p = end) {}
    VSource *s = NULL;
    if (n && end && type == BOX('s', 'i', 'd', 'x') && end - body >= 32) {
        bool wide = body[0] != 0;   // version 1: 64-bit times and offsets
        uint32_t scale = AV_RB32(body + 8);
        const uint8_t *q = body + 12 + (wide ? 16 : 8);
        int64_t pos = (end - buf) + (int64_t)(wide ? AV_RB64(body + 20) : AV_RB32(body + 16));
        int count = AV_RB16(q + 2);
        q += 4;
        if (scale && count && end - q >= 12 * (ptrdiff_t)count && (s = calloc(1, sizeof(*s)))) {
            atomic_init(&s->refs, 1);
            s->url = strdup(src->url);
            s->par = avcodec_parameters_alloc();
            s->kf = malloc(sizeof(VKeyframe) * count);
            s->duration = src->duration;
            s->fragments = true;
            s->track = AV_RB32(body + 4);
            bool ok = s->url && s->par && s->kf && avcodec_parameters_copy(s->par, src->par) >= 0;
            double at = 0;
            for (int i = 0; ok && i < count; i++, q += 12) {
                uint32_t size = AV_RB32(q), sap = AV_RB32(q + 8);
                ok = !(size >> 31) && size > 0;   // a list of lists: not handled
                if (ok && sap >> 31) s->kf[s->nkf++] = (VKeyframe){ pos, (int)size, at };   // starts with a keyframe
                pos += size;
                at += AV_RB32(q + 4) / (double)scale;
            }
            // it must cover the video, or late times would all show its last picture
            if (!ok || !s->nkf || (src->duration > 0 && at < src->duration - 5)) {
                vsource_release(s);
                s = NULL;
            }
        }
    }
    free(buf);
    return s;
}

// Where the first frame of `track` is in a fragment, from its moof
static bool first_frame(const uint8_t *moof, const uint8_t *limit, unsigned track, int64_t *offset, int *size) {
    uint32_t type;
    const uint8_t *b, *e;
    for (const uint8_t *p = moof + 8; (e = box(p, limit, &type, &b)); p = e) {
        if (type != BOX('t', 'r', 'a', 'f')) continue;
        const uint8_t *c, *z;
        for (const uint8_t *q = b; (z = box(q, e, &type, &c)); q = z) {
            if (type == BOX('t', 'f', 'h', 'd') && z - c >= 8) {
                if (AV_RB32(c + 4) != track) break;
                if (AV_RB32(c) & 1) return false;   // absolute offsets: not handled
            }
            if (type != BOX('t', 'r', 'u', 'n') || z - c < 8) continue;
            uint32_t flags = AV_RB32(c) & 0xffffff;
            if (!AV_RB32(c + 4) || !(flags & 0x001) || !(flags & 0x200)) return false;
            const uint8_t *s = c + 12 + (flags & 0x004 ? 4 : 0) + (flags & 0x100 ? 4 : 0);
            if (z - s < 4) return false;
            *offset = (int32_t)AV_RB32(c + 8);
            *size = (int)AV_RB32(s);
            return *offset >= limit - moof && *size > 0;
        }
    }
    return false;
}

// The keyframe a fragment starts with, reading no further than its end
static bool read_fragment(VThumb *t, const char *url, unsigned track, const VKeyframe *k, AVPacket *pkt) {
    AVIOContext *io = open_range(t, url, k->pos, k->pos + k->size);
    if (!io) return false;
    uint8_t head[8], *moof = NULL;
    uint32_t len = read_up_to(io, head, 8) == 8 && AV_RB32(head + 4) == BOX('m', 'o', 'o', 'f') ? AV_RB32(head) : 0;
    bool ok = len > 8 && len <= MAX_MOOF && (int64_t)len < k->size && (moof = malloc(len));
    int64_t offset = 0;
    int size = 0;
    if (ok) {
        memcpy(moof, head, 8);
        ok = read_up_to(io, moof + 8, (int)len - 8) == (int)len - 8 && first_frame(moof, moof + len, track, &offset, &size) &&
             offset + size <= k->size && avio_skip(io, offset - len) >= 0 && av_new_packet(pkt, size) == 0 &&
             read_up_to(io, pkt->data, size) == size;
    }
    free(moof);
    avio_closep(&io);
    return ok;
}

static bool read_keyframe(VThumb *t, const VSource *src, const VKeyframe *k, AVPacket *pkt) {
    if (src->fragments) return read_fragment(t, src->url, src->track, k, pkt);
    AVIOContext *io = open_range(t, src->url, k->pos, k->pos + k->size);
    bool ok = io && av_new_packet(pkt, k->size) == 0 && read_up_to(io, pkt->data, k->size) == k->size;
    avio_closep(&io);
    return ok;
}

// Decodes one picture from a keyframe packet (pkt) or, with pkt NULL, from the reopened input at its
// current place; scales it to `width`
static unsigned char *decode_scaled(VThumb *t, AVPacket *pkt, int width, int *w, int *h, double *at) {
    AVFrame *f = av_frame_alloc();
    bool got = false;
    if (f && pkt) {
        if (avcodec_send_packet(t->dec, pkt) == 0) got = avcodec_receive_frame(t->dec, f) == 0;
        if (!got && avcodec_send_packet(t->dec, NULL) == 0) got = avcodec_receive_frame(t->dec, f) == 0;   // a delaying decoder
        avcodec_flush_buffers(t->dec);
    } else if (f) {   // without an index: packets from the keyframe the seek found
        AVPacket *p = av_packet_alloc();
        for (int n = 0; p && !got && n < 600 && !interrupt_cb(t); n++) {
            if (av_read_frame(t->fmt, p) < 0) {
                avcodec_send_packet(t->dec, NULL);
                got = avcodec_receive_frame(t->dec, f) == 0;
                break;
            }
            if (p->stream_index == t->vidx && avcodec_send_packet(t->dec, p) == 0) got = avcodec_receive_frame(t->dec, f) == 0;
            av_packet_unref(p);
        }
        av_packet_free(&p);
        avcodec_flush_buffers(t->dec);
        if (got && f->best_effort_timestamp != AV_NOPTS_VALUE) {   // the frame's own time
            double start = t->fmt->start_time != AV_NOPTS_VALUE ? t->fmt->start_time / (double)AV_TIME_BASE : 0;
            *at = f->best_effort_timestamp * av_q2d(t->fmt->streams[t->vidx]->time_base) - start;
        }
    }
    unsigned char *rgba = NULL;
    if (got && f->width > 0 && f->height > 0) {
        *w = width & ~1;
        *h = (int)lround((double)f->height * *w / f->width) & ~1;
        if (*h < 2) *h = 2;
        t->sws = sws_getCachedContext(t->sws, f->width, f->height, f->format, *w, *h, AV_PIX_FMT_RGBA, SWS_BILINEAR, NULL, NULL, NULL);
        rgba = t->sws ? malloc((size_t)*w * *h * 4) : NULL;
        if (rgba) {
            uint8_t *dst[4] = { rgba, NULL, NULL, NULL };
            int linesize[4] = { *w * 4, 0, 0, 0 };
            sws_scale(t->sws, (const uint8_t *const *)f->data, f->linesize, 0, f->height, dst, linesize);
        }
    }
    av_frame_free(&f);
    return rgba;
}

// Without an index: the input opened again, at `seconds`
static bool seek_reopened(VThumb *t, VSource *src, double seconds) {
    if (t->fmt_src != src) {
        avformat_close_input(&t->fmt);
        vsource_release(t->fmt_src);
        t->fmt_src = NULL;
        t->fmt = avformat_alloc_context();
        if (!t->fmt) return false;
        t->fmt->interrupt_callback = (AVIOInterruptCB){ interrupt_cb, t };
        AVDictionary *o = NULL;
        if (is_url(src->url)) av_dict_set(&o, "rw_timeout", "10000000", 0);
        int r = avformat_open_input(&t->fmt, src->url, NULL, &o);
        av_dict_free(&o);
        if (r >= 0) r = avformat_find_stream_info(t->fmt, NULL);
        if (r < 0 || (t->vidx = av_find_best_stream(t->fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0)) < 0) {
            avformat_close_input(&t->fmt);
            return false;
        }
        for (unsigned i = 0; i < t->fmt->nb_streams; i++)
            if ((int)i != t->vidx) t->fmt->streams[i]->discard = AVDISCARD_ALL;
        t->fmt_src = vsource_retain(src);
    }
    AVStream *st = t->fmt->streams[t->vidx];
    double start = t->fmt->start_time != AV_NOPTS_VALUE ? t->fmt->start_time / (double)AV_TIME_BASE : 0;
    return av_seek_frame(t->fmt, t->vidx, (int64_t)((seconds + start) / av_q2d(st->time_base)), AVSEEK_FLAG_BACKWARD) >= 0;
}

// The picture for key (a keyframe, or a time bucket), `width` wide
static unsigned char *picture(VThumb *t, VSource *src, long key, int width, int *w, int *h, double *at) {
    if (!setup_dec(t, src)) return NULL;
    if (src->nkf) {
        const VKeyframe *k = &src->kf[key];
        AVPacket *pkt = av_packet_alloc();
        unsigned char *rgba = NULL;
        if (pkt && read_keyframe(t, src, k, pkt)) {
            pkt->flags |= AV_PKT_FLAG_KEY;
            rgba = decode_scaled(t, pkt, width, w, h, at);
            *at = k->t;
        }
        av_packet_free(&pkt);
        return rgba;
    }
    double seconds = key * BUCKET + BUCKET / 2;
    *at = seconds;
    // not cut short for a newer request: FFmpeg takes a fragment it was reading as read, and would
    // find nothing there from then on
    atomic_store(&t->job_cancellable, false);
    unsigned char *rgba = seek_reopened(t, src, seconds) ? decode_scaled(t, NULL, width, w, h, at) : NULL;
    atomic_store(&t->job_cancellable, true);
    return rgba;
}

static long key_of(const VSource *s, double seconds) {
    if (seconds < 0) seconds = 0;
    return s->nkf ? vsource_keyframe_at(s, seconds) : (long)(seconds / BUCKET);
}

static Entry *find_entry(Entry *list, int n, long key) {
    for (int i = 0; i < n; i++) if (list[i].id && list[i].key == key) return &list[i];
    return NULL;
}

static void clear_entries(Entry *list, int n) {
    for (int i = 0; i < n; i++) {
        free(list[i].rgba);
        list[i] = (Entry){ 0 };
    }
}

// The storyboard's slots in a spread-out order (61 and 100 have no common factor: every slot once)
static int board_slot(int i) { return (i * 61) % BOARD; }

static void *thumb_main(void *arg) {
    VThumb *t = arg;
    pthread_mutex_lock(&t->lock);
    for (;;) {
        bool exact = false, board = false;
        for (;;) {
            if (t->quit || (t->src && !t->idx)) break;
            exact = t->src && t->want >= 0 && !find_entry(t->cache, CACHE, t->want);
            board = t->src && t->board_on && t->board_next < BOARD && t->src->duration > 0;
            if (exact || board) break;
            pthread_cond_wait(&t->wake, &t->lock);
        }
        if (t->quit) break;
        if (!t->idx) {   // a new video: where its keyframes are
            VSource *of = vsource_retain(t->src), *idx = NULL;
            pthread_mutex_unlock(&t->lock);
            if (!of->nkf) idx = read_fragments(t, of);
            if (debug_video())
                fprintf(stderr, "vthumb: %d keyframes from %s\n", idx ? idx->nkf : of->nkf, idx ? "the list of fragments" : of->nkf ? "the index" : "nowhere: searching");
            pthread_mutex_lock(&t->lock);
            if (t->src == of && !t->idx) t->idx = vsource_retain(idx ? idx : of);
            vsource_release(idx);
            vsource_release(of);
            continue;
        }
        VSource *src = vsource_retain(t->idx);
        long key;
        int slot = -1;
        double since = t->want_since;
        if (exact) {
            key = t->want;
        } else {
            slot = board_slot(t->board_next++);
            key = key_of(src, (slot + 0.5) * src->duration / BOARD);
        }
        pthread_mutex_unlock(&t->lock);

        // a stream: wait while the requests keep changing (the pointer moving along the bar)
        double rest = exact && is_url(src->url) ? REST_NET - (mono_s() - since) : 0;
        if (rest > 0) av_usleep((unsigned)(rest * 1e6));
        if (exact && atomic_load(&t->want_key) != key) {   // moved on meanwhile
            vsource_release(src);
            pthread_mutex_lock(&t->lock);
            continue;
        }
        atomic_store(&t->job_key, exact ? key : -1);
        double t0 = mono_s(), at = 0;
        int w = 0, h = 0;
        unsigned char *rgba = picture(t, src, key, exact ? t->width : BOARD_W, &w, &h, &at);
        atomic_store(&t->job_key, -2);
        if (debug_video())
            fprintf(stderr, "vthumb: %s %.0f s: %s in %.0f ms\n", exact ? "picture" : "storyboard", at, rgba ? "read" : "not read",
                    (mono_s() - t0) * 1000);

        pthread_mutex_lock(&t->lock);
        if (rgba && src == t->idx) {
            Entry *e;
            if (exact) {   // an empty place, or the least recently used one
                e = &t->cache[0];
                for (int i = 1; i < CACHE && e->id; i++)
                    if (!t->cache[i].id || t->cache[i].used < e->used) e = &t->cache[i];
            } else {
                e = &t->board[slot];
            }
            free(e->rgba);
            *e = (Entry){ .key = key, .at = at, .id = ++t->ids, .rgba = rgba, .w = w, .h = h, .used = ++t->clock };
            rgba = NULL;
        }
        else if (!exact && src == t->idx && atomic_load(&t->want_key) >= 0)
            t->board_next--;   // a storyboard picture given up for an exact one: again later
        free(rgba);
        if (exact && t->want == key) {
            // read, or it cannot be had (not given up for a newer one): don't try again until asked anew
            t->want = -1;
            atomic_store(&t->want_key, -1);
        }
        vsource_release(src);
    }
    pthread_mutex_unlock(&t->lock);
    close_dec(t);
    avformat_close_input(&t->fmt);
    vsource_release(t->fmt_src);
    sws_freeContext(t->sws);
    return NULL;
}

VThumb *vthumb_new(int width) {
    VThumb *t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->width = width & ~1;
    t->want = -1;
    atomic_init(&t->want_key, -1);
    atomic_init(&t->job_key, -2);
    atomic_init(&t->job_cancellable, true);
    pthread_mutex_init(&t->lock, NULL);
    pthread_cond_init(&t->wake, NULL);
    t->started = pthread_create(&t->thread, NULL, thumb_main, t) == 0;
    if (!t->started) {
        vthumb_free(t);
        return NULL;
    }
    return t;
}

void vthumb_free(VThumb *t) {
    if (!t) return;
    atomic_store(&t->abort_io, true);
    pthread_mutex_lock(&t->lock);
    t->quit = true;
    pthread_cond_broadcast(&t->wake);
    pthread_mutex_unlock(&t->lock);
    if (t->started) pthread_join(t->thread, NULL);
    clear_entries(t->cache, CACHE);
    clear_entries(t->board, BOARD);
    vsource_release(t->src);
    vsource_release(t->idx);
    pthread_cond_destroy(&t->wake);
    pthread_mutex_destroy(&t->lock);
    free(t);
}

// (under lock) The pictures are of src from now on: another video, or a stream reopened with a new link
static void use_source(VThumb *t, VSource *src) {
    if (src == t->src) return;
    clear_entries(t->cache, CACHE);
    clear_entries(t->board, BOARD);
    vsource_release(t->src);
    vsource_release(t->idx);
    t->src = vsource_retain(src);
    t->idx = src->nkf ? vsource_retain(src) : NULL;   // else the worker looks for its fragments
    t->board_next = 0;
    t->want = -1;
    atomic_store(&t->want_key, -1);
}

void vthumb_prefetch(VThumb *t, VSource *src) {
    if (!t || !src) return;
    pthread_mutex_lock(&t->lock);
    use_source(t, src);
    t->board_on = true;
    pthread_cond_broadcast(&t->wake);
    pthread_mutex_unlock(&t->lock);
}

bool vthumb_get(VThumb *t, VSource *src, double seconds, unsigned *pic, double *at, unsigned char *out, int out_cap, int *w, int *h) {
    if (!t || !src) return false;
    pthread_mutex_lock(&t->lock);
    use_source(t, src);
    t->board_on = true;
    if (!t->idx) {   // asked again next frame, when the keyframes are known
        pthread_cond_broadcast(&t->wake);
        pthread_mutex_unlock(&t->lock);
        return false;
    }
    long key = key_of(t->idx, seconds);
    Entry *e = find_entry(t->cache, CACHE, key);
    if (e) {
        e->used = ++t->clock;
    } else {
        if (t->want != key) {
            t->want = key;
            t->want_since = mono_s();
            atomic_store(&t->want_key, key);
        }
        // meanwhile the storyboard's nearest picture, if one is close enough to stand in
        double near = src->duration > 0 ? src->duration / BOARD : 0;
        for (int i = 0; i < BOARD; i++) {
            if (!t->board[i].id || fabs(t->board[i].at - seconds) > near) continue;
            if (!e || fabs(t->board[i].at - seconds) < fabs(e->at - seconds)) e = &t->board[i];
        }
    }
    pthread_cond_broadcast(&t->wake);
    if (e && e->id != *pic && (size_t)e->w * e->h * 4 <= (size_t)out_cap) {
        memcpy(out, e->rgba, (size_t)e->w * e->h * 4);
        *w = e->w;
        *h = e->h;
        *at = e->at;
        *pic = e->id;
    }
    pthread_mutex_unlock(&t->lock);
    return e != NULL;
}
