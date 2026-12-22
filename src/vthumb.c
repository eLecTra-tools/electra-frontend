// vthumb.c - Small pictures of a video at given times, for the seek bar's preview (see vthumb.h)
#include "vthumb.h"

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/time.h>
#include <libswscale/swscale.h>

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CACHE 48             // pictures kept
#define BUCKET 2.0           // seconds a cached picture stands for
#define REST_NET 0.12        // a stream's request waits this long for a newer one (the pointer moving on)

typedef struct {
    long bucket;             // -1: empty
    double at;               // the time of the frame shown
    unsigned char *rgba;
    int w, h;
    unsigned used;
} Entry;

struct VThumb {
    int width;
    pthread_t thread;
    bool started;
    atomic_bool abort_io;
    pthread_mutex_t lock;
    pthread_cond_t wake;
    // ---- protected by lock
    bool quit;
    char *want_url;          // the newest request
    long want_bucket;        // -1: none
    double want_since;       // when it came
    Entry cache[CACHE];
    unsigned clock;
    char *cache_url;         // the input the cache is for
    // ---- worker thread only
    char *url;               // the input opened
    AVFormatContext *fmt;
    AVCodecContext *vctx;
    int vidx;
    struct SwsContext *sws;
};

static double mono_s(void) { return av_gettime_relative() / 1e6; }

static int interrupt_cb(void *arg) { return atomic_load(&((VThumb *)arg)->abort_io); }

static bool is_url(const char *path) {
    const char *p = strstr(path, "://");
    return p && strncmp(path, "file://", 7) != 0;
}

static void close_input(VThumb *t) {
    avcodec_free_context(&t->vctx);
    avformat_close_input(&t->fmt);
    sws_freeContext(t->sws);
    t->sws = NULL;
    free(t->url);
    t->url = NULL;
}

static bool open_input(VThumb *t, const char *url) {
    close_input(t);
    t->fmt = avformat_alloc_context();
    if (!t->fmt) return false;
    t->fmt->interrupt_callback = (AVIOInterruptCB){ interrupt_cb, t };
    AVDictionary *opts = NULL;
    if (is_url(url)) {
        av_dict_set(&opts, "reconnect", "1", 0);
        av_dict_set(&opts, "rw_timeout", "10000000", 0);
    }
    int r = avformat_open_input(&t->fmt, url, NULL, &opts);
    av_dict_free(&opts);
    if (r < 0) return false;   // the context is freed on failure
    if (avformat_find_stream_info(t->fmt, NULL) < 0) return false;
    t->vidx = av_find_best_stream(t->fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    if (t->vidx < 0) return false;
    const AVCodecParameters *par = t->fmt->streams[t->vidx]->codecpar;
    const AVCodec *codec = avcodec_find_decoder(par->codec_id);
    if (!codec || !(t->vctx = avcodec_alloc_context3(codec))) return false;
    if (avcodec_parameters_to_context(t->vctx, par) < 0) return false;
    t->vctx->thread_count = 1;   // one picture at a time: no need to take cores from playback
    t->vctx->pkt_timebase = t->fmt->streams[t->vidx]->time_base;
    if (avcodec_open2(t->vctx, codec, NULL) < 0) return false;
    // only the video's packets are of any use
    for (unsigned i = 0; i < t->fmt->nb_streams; i++)
        if ((int)i != t->vidx) t->fmt->streams[i]->discard = AVDISCARD_ALL;
    t->url = strdup(url);
    return t->url != NULL;
}

// The keyframe at or before `seconds`, scaled to the width: malloc'd RGBA, or NULL
static unsigned char *grab(VThumb *t, double seconds, int *w, int *h, double *at) {
    AVStream *st = t->fmt->streams[t->vidx];
    double start = t->fmt->start_time != AV_NOPTS_VALUE ? t->fmt->start_time / (double)AV_TIME_BASE : 0;
    int64_t ts = (int64_t)((seconds + start) / av_q2d(st->time_base));
    if (av_seek_frame(t->fmt, t->vidx, ts, AVSEEK_FLAG_BACKWARD) < 0) return NULL;
    avcodec_flush_buffers(t->vctx);
    AVPacket *pkt = av_packet_alloc();
    AVFrame *f = av_frame_alloc();
    unsigned char *rgba = NULL;
    bool got = false;
    for (int packets = 0; !got && packets < 600 && pkt && f && !atomic_load(&t->abort_io); packets++) {
        int r = av_read_frame(t->fmt, pkt);
        if (r < 0) {
            avcodec_send_packet(t->vctx, NULL);   // the end: what the decoder holds
            got = avcodec_receive_frame(t->vctx, f) == 0;
            break;
        }
        if (pkt->stream_index == t->vidx && avcodec_send_packet(t->vctx, pkt) == 0) got = avcodec_receive_frame(t->vctx, f) == 0;
        av_packet_unref(pkt);
    }
    if (got && f->width > 0 && f->height > 0) {
        *w = t->width;
        *h = (int)lround((double)f->height * t->width / f->width) & ~1;
        if (*h < 2) *h = 2;
        t->sws = sws_getCachedContext(t->sws, f->width, f->height, f->format, *w, *h, AV_PIX_FMT_RGBA, SWS_BILINEAR, NULL, NULL, NULL);
        rgba = t->sws ? malloc((size_t)*w * *h * 4) : NULL;
        if (rgba) {
            uint8_t *dst[4] = { rgba, NULL, NULL, NULL };
            int linesize[4] = { *w * 4, 0, 0, 0 };
            sws_scale(t->sws, (const uint8_t *const *)f->data, f->linesize, 0, f->height, dst, linesize);
            int64_t pts = f->best_effort_timestamp;
            *at = pts != AV_NOPTS_VALUE ? pts * av_q2d(st->time_base) - start : seconds;
        }
    }
    av_frame_free(&f);
    av_packet_free(&pkt);
    return rgba;
}

static Entry *find_entry(VThumb *t, long bucket) {
    for (int i = 0; i < CACHE; i++)
        if (t->cache[i].bucket == bucket && t->cache[i].rgba) return &t->cache[i];
    return NULL;
}

static void clear_cache(VThumb *t) {
    for (int i = 0; i < CACHE; i++) {
        free(t->cache[i].rgba);
        t->cache[i] = (Entry){ .bucket = -1 };
    }
}

static void *thumb_main(void *arg) {
    VThumb *t = arg;
    pthread_mutex_lock(&t->lock);
    for (;;) {
        while (!t->quit && (t->want_bucket < 0 || find_entry(t, t->want_bucket))) pthread_cond_wait(&t->wake, &t->lock);
        if (t->quit) break;
        char *url = strdup(t->want_url);
        long bucket = t->want_bucket;
        double since = t->want_since;
        pthread_mutex_unlock(&t->lock);
        if (!url) {
            pthread_mutex_lock(&t->lock);
            t->want_bucket = -1;
            continue;
        }
        // a stream: wait while the requests keep changing (the pointer moving along the bar)
        double rest = is_url(url) ? REST_NET - (mono_s() - since) : 0;
        if (rest > 0) {
            av_usleep((unsigned)(rest * 1e6));
            pthread_mutex_lock(&t->lock);
            bool newer = t->want_bucket != bucket || strcmp(t->want_url, url) != 0;
            pthread_mutex_unlock(&t->lock);
            if (newer) {
                free(url);
                pthread_mutex_lock(&t->lock);
                continue;
            }
        }
        unsigned char *rgba = NULL;
        int w = 0, h = 0;
        double at = 0;
        if (!t->url || strcmp(t->url, url) != 0) {
            if (!open_input(t, url)) close_input(t);
        }
        if (t->url) rgba = grab(t, bucket * BUCKET + BUCKET / 2, &w, &h, &at);
        pthread_mutex_lock(&t->lock);
        if (!t->cache_url || strcmp(t->cache_url, url) != 0) {   // another input: its pictures only
            clear_cache(t);
            free(t->cache_url);
            t->cache_url = url;
            url = NULL;
        }
        free(url);
        if (rgba) {   // into an empty place, or the least recently used one
            Entry *e = &t->cache[0];
            for (int i = 1; i < CACHE && e->rgba; i++)
                if (!t->cache[i].rgba || t->cache[i].used < e->used) e = &t->cache[i];
            free(e->rgba);
            *e = (Entry){ .bucket = bucket, .at = at, .rgba = rgba, .w = w, .h = h, .used = ++t->clock };
        } else if (t->want_bucket == bucket) {
            t->want_bucket = -1;   // it cannot be had: not again until asked anew
        }
    }
    pthread_mutex_unlock(&t->lock);
    close_input(t);
    return NULL;
}

VThumb *vthumb_new(int width) {
    VThumb *t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->width = width & ~1;
    t->want_bucket = -1;
    for (int i = 0; i < CACHE; i++) t->cache[i].bucket = -1;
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
    clear_cache(t);
    free(t->want_url);
    free(t->cache_url);
    pthread_cond_destroy(&t->wake);
    pthread_mutex_destroy(&t->lock);
    free(t);
}

bool vthumb_get(VThumb *t, const char *url, double seconds, double *at, unsigned char *out, int out_cap, int *w, int *h) {
    long bucket = seconds < 0 ? 0 : (long)(seconds / BUCKET);
    pthread_mutex_lock(&t->lock);
    bool same_input = t->cache_url && !strcmp(t->cache_url, url);
    Entry *e = same_input ? find_entry(t, bucket) : NULL;
    if (e) {
        e->used = ++t->clock;
        if (e->at != *at && (size_t)e->w * e->h * 4 <= (size_t)out_cap) {
            memcpy(out, e->rgba, (size_t)e->w * e->h * 4);
            *w = e->w;
            *h = e->h;
            *at = e->at;
        }
    } else if (t->want_bucket != bucket || !t->want_url || strcmp(t->want_url, url) != 0) {
        free(t->want_url);
        t->want_url = strdup(url);
        t->want_bucket = t->want_url ? bucket : -1;
        t->want_since = mono_s();
        pthread_cond_broadcast(&t->wake);
    }
    pthread_mutex_unlock(&t->lock);
    return e != NULL;
}
