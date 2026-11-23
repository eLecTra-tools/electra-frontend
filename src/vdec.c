// vdec.c - Threaded FFmpeg decoder: RGBA video frames + interleaved stereo float audio
#include "vdec.h"

#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VQ 5                 // decoded frames buffered ahead of the playhead
#define AUDIO_SECONDS 4      // audio ring capacity (at 3x speed this lasts 1.3 s)
#define STRETCH_CHUNK 1024   // samples fed to the tempo filter at a time
#define MAX_SIDE 1920        // larger videos are scaled down to this width
#define MAX_PENDING 1024     // demuxed video packets waiting for queue space (~40 s at 25 fps)

struct VDec {
    AVFormatContext *fmt;
    AVCodecContext *vctx, *actx;
    int vidx, aidx;
    AVRational vtb, atb;
    double start;            // container start time, subtracted from every timestamp
    struct SwsContext *sws;  // decoder thread only
    SwrContext *swr;         // decoder thread only
    int w, h, rate;
    double duration;

    pthread_t thread;
    bool thread_started;
    atomic_bool abort_io;    // makes blocking network reads return (closing)
    const atomic_bool *cancel;   // the caller's flag for giving up an open in progress
    bool network;            // read from a URL: buffers can run dry while data is on its way
    pthread_mutex_t lock;
    pthread_cond_t wake;     // decoder waits here for space, a seek or quit

    // ---- protected by lock
    bool quit, eof, seek_req;
    bool read_error;         // the input failed before its end (a dropped or expired stream)
    double seek_to, drop_before;
    unsigned serial;         // bumped on every seek; stale decoded data is discarded
    unsigned char *frames[VQ];
    double fpts[VQ];
    int vq_head, vq_count;
    float *ring;
    int ring_cap, ring_head, ring_count;
    double ring_end;         // pts just after the last buffered sample
    double speed;            // playback rate set by the consumer
    bool stretch_reset;      // buffered audio was dropped (seek): restart the tempo filter
    double stretch_lag;      // media seconds taken from the ring but not played yet

    // Tempo filter (FFmpeg's atempo: faster without raising the pitch), used only by the thread
    // reading audio, from the first time the speed is not 1
    AVFilterGraph *graph;
    AVFilterContext *src, *tempo, *sink;
    AVFrame *st_frame;
    double st_speed;         // tempo the filter runs at
    float *st_buf;           // filtered samples not handed out yet
    int st_cap, st_len, st_pos;
    double st_in, st_out;    // media samples fed in / played out since the filter started

    float *conv;             // resampler output, decoder thread only
    int conv_cap;

    // Video packets read ahead of the decoded-frame queue, decoder thread only. Files often store
    // video a second or more ahead of the matching audio: parking those packets lets the reader
    // reach the audio instead of starving it while the frame queue is full.
    AVPacket *pending[MAX_PENDING];
    int pend_head, pend_count;
};

static double ts_seconds(VDec *d, int64_t ts, AVRational tb) {
    if (ts == AV_NOPTS_VALUE) return NAN;
    return ts * av_q2d(tb) - d->start;
}

static int open_codec(VDec *d, int idx, AVCodecContext **out) {
    AVStream *st = d->fmt->streams[idx];
    const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!codec) return -1;
    AVCodecContext *c = avcodec_alloc_context3(codec);
    if (!c) return -1;
    if (avcodec_parameters_to_context(c, st->codecpar) < 0) {
        avcodec_free_context(&c);
        return -1;
    }
    const char *threads = getenv("VDEC_THREADS");
    c->thread_count = threads ? atoi(threads) : 0;
    c->pkt_timebase = st->time_base;
    if (avcodec_open2(c, codec, NULL) < 0) {
        avcodec_free_context(&c);
        return -1;
    }
    *out = c;
    return 0;
}

/* ---------------------------------------------------------------- decoder thread */

static bool stale(VDec *d, unsigned serial) {
    pthread_mutex_lock(&d->lock);
    bool s = d->quit || d->serial != serial;
    pthread_mutex_unlock(&d->lock);
    return s;
}

static void push_video(VDec *d, AVFrame *f, unsigned serial) {
    double pts = ts_seconds(d, f->best_effort_timestamp, d->vtb);
    if (isnan(pts)) pts = 0;
    double dur = f->duration > 0 ? f->duration * av_q2d(d->vtb) : 0.04;

    pthread_mutex_lock(&d->lock);
    if (pts + dur <= d->drop_before) {   // decoding up to an accurate seek target
        pthread_mutex_unlock(&d->lock);
        return;
    }
    while (d->vq_count == VQ && !d->quit && d->serial == serial) pthread_cond_wait(&d->wake, &d->lock);
    if (d->quit || d->serial != serial) {
        pthread_mutex_unlock(&d->lock);
        return;
    }
    int slot = (d->vq_head + d->vq_count) % VQ;   // reserved: readers only see pushed slots
    pthread_mutex_unlock(&d->lock);

    d->sws = sws_getCachedContext(d->sws, f->width, f->height, f->format, d->w, d->h, AV_PIX_FMT_RGBA,
                                  SWS_BILINEAR, NULL, NULL, NULL);
    if (!d->sws) return;
    uint8_t *dst[4] = { d->frames[slot], NULL, NULL, NULL };
    int linesize[4] = { d->w * 4, 0, 0, 0 };
    sws_scale(d->sws, (const uint8_t *const *)f->data, f->linesize, 0, f->height, dst, linesize);

    pthread_mutex_lock(&d->lock);
    if (!d->quit && d->serial == serial) {
        d->fpts[slot] = pts;
        d->vq_count++;
    }
    pthread_mutex_unlock(&d->lock);
}

static void push_audio(VDec *d, AVFrame *f, unsigned serial) {
    double pts = ts_seconds(d, f->best_effort_timestamp, d->atb);
    int max_out = swr_get_out_samples(d->swr, f->nb_samples);
    if (max_out <= 0) return;
    if (max_out > d->conv_cap) {
        float *grown = realloc(d->conv, (size_t)max_out * 2 * sizeof(float));
        if (!grown) return;
        d->conv = grown;
        d->conv_cap = max_out;
    }
    uint8_t *out[1] = { (uint8_t *)d->conv };
    int n = swr_convert(d->swr, out, max_out, (const uint8_t **)f->extended_data, f->nb_samples);
    if (n <= 0) return;

    int written = 0;
    pthread_mutex_lock(&d->lock);
    if (!isnan(pts) && pts < d->drop_before) written = (int)((d->drop_before - pts) * d->rate);
    while (written < n) {
        while (d->ring_count == d->ring_cap && !d->quit && d->serial == serial) pthread_cond_wait(&d->wake, &d->lock);
        if (d->quit || d->serial != serial) break;
        int chunk = d->ring_cap - d->ring_count;
        if (chunk > n - written) chunk = n - written;
        int tail = (d->ring_head + d->ring_count) % d->ring_cap;
        int first = chunk < d->ring_cap - tail ? chunk : d->ring_cap - tail;
        memcpy(d->ring + (size_t)tail * 2, d->conv + (size_t)written * 2, (size_t)first * 2 * sizeof(float));
        memcpy(d->ring, d->conv + (size_t)(written + first) * 2, (size_t)(chunk - first) * 2 * sizeof(float));
        d->ring_count += chunk;
        written += chunk;
        d->ring_end = isnan(pts) ? d->ring_end + (double)chunk / d->rate : pts + (double)written / d->rate;
    }
    pthread_mutex_unlock(&d->lock);
}

static void decode_packet(VDec *d, AVCodecContext *c, AVPacket *pkt, AVFrame *f, unsigned serial) {
    if (avcodec_send_packet(c, pkt) < 0) return;
    while (avcodec_receive_frame(c, f) == 0) {
        if (!stale(d, serial)) {
            if (c == d->vctx) push_video(d, f, serial);
            else push_audio(d, f, serial);
        }
        av_frame_unref(f);
    }
}

static void drop_pending(VDec *d) {
    while (d->pend_count > 0) {
        av_packet_free(&d->pending[d->pend_head]);
        d->pend_head = (d->pend_head + 1) % MAX_PENDING;
        d->pend_count--;
    }
}

static void *decode_main(void *arg) {
    VDec *d = arg;
    AVPacket *pkt = av_packet_alloc();
    AVFrame *frame = av_frame_alloc();
    bool read_eof = false;   // demuxer exhausted; pending packets may remain
    for (;;) {
        pthread_mutex_lock(&d->lock);
        bool vspace, aroom;
        for (;;) {
            vspace = d->vq_count < VQ;
            // keep reading while at least 1/4 s of the audio ring is free, so a push never blocks for long
            aroom = !d->actx || d->ring_count <= d->ring_cap - d->rate / 4;
            bool can_decode = d->pend_count > 0 && vspace;
            bool can_read = !read_eof && (d->pend_count == 0 || (aroom && d->pend_count < MAX_PENDING));
            bool can_drain = read_eof && d->pend_count == 0 && !d->eof;
            if (d->quit || d->seek_req || can_decode || can_read || can_drain) break;
            pthread_cond_wait(&d->wake, &d->lock);
        }
        if (d->quit) {
            pthread_mutex_unlock(&d->lock);
            break;
        }
        if (d->seek_req) {
            double t = d->seek_to;
            d->seek_req = false;
            pthread_mutex_unlock(&d->lock);
            drop_pending(d);
            read_eof = false;
            int64_t ts = (int64_t)((t + d->start) * AV_TIME_BASE);
            avformat_seek_file(d->fmt, -1, INT64_MIN, ts, ts, 0);   // nearest keyframe at or before ts
            avcodec_flush_buffers(d->vctx);
            if (d->actx) avcodec_flush_buffers(d->actx);
            if (d->swr) swr_init(d->swr);   // drop resampler history
            continue;
        }
        unsigned serial = d->serial;
        pthread_mutex_unlock(&d->lock);

        if (d->pend_count > 0 && vspace) {   // decoded frames are needed soonest
            AVPacket *p = d->pending[d->pend_head];
            d->pend_head = (d->pend_head + 1) % MAX_PENDING;
            d->pend_count--;
            decode_packet(d, d->vctx, p, frame, serial);
            av_packet_free(&p);
            continue;
        }
        if (read_eof) {   // everything decoded: drain the decoders
            decode_packet(d, d->vctx, NULL, frame, serial);
            if (d->actx) decode_packet(d, d->actx, NULL, frame, serial);
            pthread_mutex_lock(&d->lock);
            if (d->serial == serial) d->eof = true;
            pthread_mutex_unlock(&d->lock);
            continue;
        }
        int r = av_read_frame(d->fmt, pkt);
        if (r < 0) {
            read_eof = true;
            if (r != AVERROR_EOF && !atomic_load(&d->abort_io)) {   // not the end: the stream broke
                pthread_mutex_lock(&d->lock);
                d->read_error = true;
                pthread_mutex_unlock(&d->lock);
            }
            continue;
        }
        if (pkt->stream_index == d->vidx) {
            AVPacket *p = av_packet_alloc();
            if (p) {
                av_packet_move_ref(p, pkt);
                d->pending[(d->pend_head + d->pend_count) % MAX_PENDING] = p;
                d->pend_count++;
            }
        } else if (pkt->stream_index == d->aidx) {
            decode_packet(d, d->actx, pkt, frame, serial);
        }
        av_packet_unref(pkt);
    }
    drop_pending(d);
    av_frame_free(&frame);
    av_packet_free(&pkt);
    return NULL;
}

/* ---------------------------------------------------------------- public API */

// FFmpeg polls this during blocking I/O: non-zero aborts the read
static int interrupt_cb(void *arg) {
    VDec *d = arg;
    return atomic_load(&d->abort_io) || (d->cancel && atomic_load(d->cancel));
}

static bool is_url(const char *path) {
    const char *p = strstr(path, "://");
    return p && strncmp(path, "file://", 7) != 0;
}

VDec *vdec_open(const char *path, int audio_rate, char *err, int errlen) { return vdec_open_cancellable(path, audio_rate, NULL, err, errlen); }

VDec *vdec_open_cancellable(const char *path, int audio_rate, const atomic_bool *cancel, char *err, int errlen) {
    av_log_set_level(AV_LOG_ERROR);
    VDec *d = calloc(1, sizeof(*d));
    if (!d) return NULL;
    d->vidx = d->aidx = -1;
    d->rate = audio_rate > 0 ? audio_rate : 48000;
    d->speed = d->st_speed = 1;
    pthread_mutex_init(&d->lock, NULL);
    pthread_cond_init(&d->wake, NULL);
    const char *why = NULL;

    d->cancel = cancel;
    d->network = is_url(path);
    d->fmt = avformat_alloc_context();
    if (!d->fmt) { why = "out of memory"; goto fail; }
    d->fmt->interrupt_callback = (AVIOInterruptCB){ interrupt_cb, d };
    AVDictionary *opts = NULL;
    if (d->network) {
        av_dict_set(&opts, "reconnect", "1", 0);             // resume after a dropped connection
        av_dict_set(&opts, "reconnect_on_network_error", "1", 0);
        av_dict_set(&opts, "reconnect_delay_max", "4", 0);
        av_dict_set(&opts, "rw_timeout", "20000000", 0);     // µs without data before a read fails
    }
    int r = avformat_open_input(&d->fmt, path, NULL, &opts);
    av_dict_free(&opts);
    if (r < 0) {
        why = interrupt_cb(d) ? "cancelled" : (d->network ? "cannot connect to the stream" : "cannot open file");
        goto fail;
    }
    if (avformat_find_stream_info(d->fmt, NULL) < 0) { why = "cannot read stream info"; goto fail; }
    d->vidx = av_find_best_stream(d->fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    if (d->vidx < 0) { why = "no video stream"; goto fail; }
    if (open_codec(d, d->vidx, &d->vctx) < 0) { why = "unsupported video codec"; goto fail; }
    d->aidx = av_find_best_stream(d->fmt, AVMEDIA_TYPE_AUDIO, -1, d->vidx, NULL, 0);
    if (d->aidx >= 0 && open_codec(d, d->aidx, &d->actx) < 0) d->aidx = -1;

    d->vtb = d->fmt->streams[d->vidx]->time_base;
    if (d->aidx >= 0) d->atb = d->fmt->streams[d->aidx]->time_base;
    d->start = d->fmt->start_time != AV_NOPTS_VALUE ? d->fmt->start_time / (double)AV_TIME_BASE : 0;
    if (d->fmt->duration != AV_NOPTS_VALUE) d->duration = d->fmt->duration / (double)AV_TIME_BASE;

    d->w = d->vctx->width;
    d->h = d->vctx->height;
    if (d->w <= 0 || d->h <= 0) { why = "invalid video size"; goto fail; }
    if (d->w > MAX_SIDE) {
        d->h = (int)((double)d->h * MAX_SIDE / d->w) & ~1;
        d->w = MAX_SIDE;
    }
    for (int i = 0; i < VQ; i++) {
        d->frames[i] = calloc((size_t)d->w * d->h, 4);
        if (!d->frames[i]) { why = "out of memory"; goto fail; }
    }

    if (d->actx) {
        AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
        if (swr_alloc_set_opts2(&d->swr, &stereo, AV_SAMPLE_FMT_FLT, d->rate, &d->actx->ch_layout,
                                d->actx->sample_fmt, d->actx->sample_rate, 0, NULL) < 0 ||
            swr_init(d->swr) < 0) {
            swr_free(&d->swr);
            avcodec_free_context(&d->actx);
            d->aidx = -1;
        } else {
            d->ring_cap = d->rate * AUDIO_SECONDS;
            d->ring = malloc((size_t)d->ring_cap * 2 * sizeof(float));
            if (!d->ring) { why = "out of memory"; goto fail; }
        }
    }

    if (d->cancel && atomic_load(d->cancel)) { why = "cancelled"; goto fail; }
    d->cancel = NULL;   // the caller's flag only covers the open
    if (pthread_create(&d->thread, NULL, decode_main, d) != 0) { why = "cannot start decoder thread"; goto fail; }
    d->thread_started = true;
    return d;

fail:
    snprintf(err, errlen, "%s", why);
    vdec_close(d);
    return NULL;
}

void vdec_close(VDec *d) {
    if (!d) return;
    atomic_store(&d->abort_io, true);   // a network read in progress returns now
    if (d->thread_started) {
        pthread_mutex_lock(&d->lock);
        d->quit = true;
        pthread_cond_broadcast(&d->wake);
        pthread_mutex_unlock(&d->lock);
        pthread_join(d->thread, NULL);
    }
    avcodec_free_context(&d->vctx);
    avcodec_free_context(&d->actx);
    avformat_close_input(&d->fmt);
    sws_freeContext(d->sws);
    swr_free(&d->swr);
    for (int i = 0; i < VQ; i++) free(d->frames[i]);
    free(d->ring);
    free(d->conv);
    avfilter_graph_free(&d->graph);
    av_frame_free(&d->st_frame);
    free(d->st_buf);
    pthread_cond_destroy(&d->wake);
    pthread_mutex_destroy(&d->lock);
    free(d);
}

int vdec_width(const VDec *d) { return d->w; }
int vdec_height(const VDec *d) { return d->h; }
double vdec_duration(const VDec *d) { return d->duration; }
bool vdec_has_audio(const VDec *d) { return d->actx != NULL; }

bool vdec_take_frame(VDec *d, double clock, bool force, unsigned char *rgba, double *pts) {
    pthread_mutex_lock(&d->lock);
    int take = -1;
    if (force && d->vq_count > 0) {
        take = d->vq_head;
        d->vq_head = (d->vq_head + 1) % VQ;
        d->vq_count--;
    } else {
        while (d->vq_count > 0 && d->fpts[d->vq_head] <= clock) {
            take = d->vq_head;
            d->vq_head = (d->vq_head + 1) % VQ;
            d->vq_count--;
        }
    }
    if (take >= 0) {
        // the slot stays untouched until we unlock: the decoder only reserves slots under the lock
        memcpy(rgba, d->frames[take], (size_t)d->w * d->h * 4);
        *pts = d->fpts[take];
        pthread_cond_broadcast(&d->wake);
    }
    pthread_mutex_unlock(&d->lock);
    return take >= 0;
}

static int ring_read(VDec *d, float *out, int frames) {
    pthread_mutex_lock(&d->lock);
    int n = frames < d->ring_count ? frames : d->ring_count;
    if (n > 0) {
        int first = n < d->ring_cap - d->ring_head ? n : d->ring_cap - d->ring_head;
        memcpy(out, d->ring + (size_t)d->ring_head * 2, (size_t)first * 2 * sizeof(float));
        memcpy(out + (size_t)first * 2, d->ring, (size_t)(n - first) * 2 * sizeof(float));
        d->ring_head = (d->ring_head + n) % d->ring_cap;
        d->ring_count -= n;
        pthread_cond_broadcast(&d->wake);
    }
    pthread_mutex_unlock(&d->lock);
    return n;
}

static void stretch_free(VDec *d) {
    avfilter_graph_free(&d->graph);
    d->src = d->tempo = d->sink = NULL;
    d->st_len = d->st_pos = 0;
    d->st_in = d->st_out = 0;
}

// abuffer -> atempo -> aformat (back to interleaved float stereo) -> abuffersink
static bool stretch_build(VDec *d, double speed) {
    stretch_free(d);
    if (!d->st_frame && !(d->st_frame = av_frame_alloc())) return false;
    d->graph = avfilter_graph_alloc();
    if (!d->graph) return false;
    char args[128], tempo[32];
    snprintf(args, sizeof(args), "sample_rate=%d:sample_fmt=flt:channel_layout=stereo:time_base=1/%d", d->rate, d->rate);
    snprintf(tempo, sizeof(tempo), "tempo=%.4f", speed);
    AVFilterContext *fmt = NULL;
    bool ok = avfilter_graph_create_filter(&d->src, avfilter_get_by_name("abuffer"), "in", args, NULL, d->graph) >= 0 &&
              avfilter_graph_create_filter(&d->tempo, avfilter_get_by_name("atempo"), "tempo", tempo, NULL, d->graph) >= 0 &&
              avfilter_graph_create_filter(&fmt, avfilter_get_by_name("aformat"), "fmt", "sample_fmts=flt:channel_layouts=stereo",
                                           NULL, d->graph) >= 0 &&
              avfilter_graph_create_filter(&d->sink, avfilter_get_by_name("abuffersink"), "out", NULL, NULL, d->graph) >= 0 &&
              avfilter_link(d->src, 0, d->tempo, 0) >= 0 && avfilter_link(d->tempo, 0, fmt, 0) >= 0 &&
              avfilter_link(fmt, 0, d->sink, 0) >= 0 && avfilter_graph_config(d->graph, NULL) >= 0;
    if (!ok) stretch_free(d);
    d->st_speed = speed;
    return ok;
}

// Fills out from the tempo filter, feeding it from the ring as needed; returns frames written
static int stretch_read(VDec *d, float *out, int frames) {
    int got = 0;
    while (got < frames) {
        if (d->st_pos < d->st_len) {
            int n = d->st_len - d->st_pos < frames - got ? d->st_len - d->st_pos : frames - got;
            memcpy(out + (size_t)got * 2, d->st_buf + (size_t)d->st_pos * 2, (size_t)n * 2 * sizeof(float));
            d->st_pos += n;
            got += n;
            continue;
        }
        AVFrame *f = d->st_frame;
        int r = av_buffersink_get_frame(d->sink, f);
        if (r >= 0) {
            if (f->nb_samples > d->st_cap) {
                float *grown = realloc(d->st_buf, (size_t)f->nb_samples * 2 * sizeof(float));
                if (!grown) {
                    av_frame_unref(f);
                    break;
                }
                d->st_buf = grown;
                d->st_cap = f->nb_samples;
            }
            memcpy(d->st_buf, f->data[0], (size_t)f->nb_samples * 2 * sizeof(float));
            d->st_len = f->nb_samples;
            d->st_pos = 0;
            av_frame_unref(f);
            continue;
        }
        if (r != AVERROR(EAGAIN)) break;
        // the filter wants more input
        f->nb_samples = STRETCH_CHUNK;
        f->format = AV_SAMPLE_FMT_FLT;
        f->sample_rate = d->rate;
        av_channel_layout_default(&f->ch_layout, 2);
        if (av_frame_get_buffer(f, 0) < 0) break;
        int n = ring_read(d, (float *)f->data[0], STRETCH_CHUNK);
        if (n == 0) {
            av_frame_unref(f);
            break;   // underrun: the decoder is behind
        }
        f->nb_samples = n;
        f->pts = (int64_t)d->st_in;
        d->st_in += n;
        if (av_buffersrc_add_frame(d->src, f) < 0) {
            av_frame_unref(f);
            break;
        }
    }
    return got;
}

int vdec_read_audio(VDec *d, float *out, int frames) {
    pthread_mutex_lock(&d->lock);
    double speed = d->speed;
    bool reset = d->stretch_reset;
    d->stretch_reset = false;
    pthread_mutex_unlock(&d->lock);

    if (reset) stretch_free(d);
    if (speed != d->st_speed || (reset && speed != 1)) {
        // change the tempo of the running filter (no gap); start one the first time
        char arg[32];
        snprintf(arg, sizeof(arg), "%.4f", speed);
        bool changed = d->graph && avfilter_graph_send_command(d->graph, "tempo", "tempo", arg, NULL, 0, 0) >= 0;
        if (!changed && speed != 1) stretch_build(d, speed);
        d->st_speed = speed;
    }
    if (!d->graph) return ring_read(d, out, frames);   // normal speed: straight from the ring

    int got = stretch_read(d, out, frames);
    d->st_out += got * d->st_speed;
    pthread_mutex_lock(&d->lock);
    d->stretch_lag = d->stretch_reset ? 0 : fmax(0, (d->st_in - d->st_out) / d->rate);
    pthread_mutex_unlock(&d->lock);
    return got;
}

void vdec_set_speed(VDec *d, double speed) {
    pthread_mutex_lock(&d->lock);
    d->speed = speed;
    pthread_mutex_unlock(&d->lock);
}

void vdec_skip_audio(VDec *d, double until) {
    pthread_mutex_lock(&d->lock);
    double first = d->ring_end - (double)d->ring_count / d->rate;
    int n = (int)((until - first) * d->rate);
    if (n > d->ring_count) n = d->ring_count;
    if (n > 0) {
        d->ring_head = (d->ring_head + n) % d->ring_cap;
        d->ring_count -= n;
        pthread_cond_broadcast(&d->wake);
    }
    pthread_mutex_unlock(&d->lock);
}

bool vdec_audio_clock(VDec *d, double *t) {
    pthread_mutex_lock(&d->lock);
    bool ok = d->ring_count > 0;
    if (ok) *t = d->ring_end - (double)d->ring_count / d->rate - d->stretch_lag;
    pthread_mutex_unlock(&d->lock);
    return ok;
}

void vdec_seek(VDec *d, double t) {
    if (t < 0) t = 0;
    pthread_mutex_lock(&d->lock);
    d->serial++;
    d->seek_req = true;
    d->seek_to = t;
    d->drop_before = t;
    d->vq_count = 0;
    d->ring_count = 0;
    d->ring_end = t;
    d->stretch_reset = true;
    d->stretch_lag = 0;
    d->eof = false;
    d->read_error = false;
    pthread_cond_broadcast(&d->wake);
    pthread_mutex_unlock(&d->lock);
}

bool vdec_finished(VDec *d) {
    pthread_mutex_lock(&d->lock);
    bool done = d->eof && !d->read_error && d->vq_count == 0 && d->ring_count == 0;   // a broken stream has not ended
    pthread_mutex_unlock(&d->lock);
    return done;
}

bool vdec_starved(VDec *d) {
    if (!d->network) return false;   // files are read faster than they play
    pthread_mutex_lock(&d->lock);
    bool dry = (!d->eof || d->read_error) && d->vq_count == 0 && (!d->actx || d->ring_count == 0);
    pthread_mutex_unlock(&d->lock);
    return dry;
}

bool vdec_failed(VDec *d) {
    pthread_mutex_lock(&d->lock);
    bool f = d->read_error;
    pthread_mutex_unlock(&d->lock);
    return f;
}
