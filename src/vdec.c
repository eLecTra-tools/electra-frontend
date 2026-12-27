// vdec.c - Threaded FFmpeg decoder: RGBA video frames + interleaved stereo float audio
//
// Two threads: the reader demuxes packets into a queue per stream, as far ahead as AHEAD_NET /
// AHEAD_FILE seconds of media, and the decoder decodes from those queues whenever the frame queue or
// the audio ring has room. A slow network read never holds up decoding, and for streams a large
// read-ahead covers slow patches. The reader also watches the connection: no bytes for
// STALL_SECONDS and it resumes reading where it was (a new HTTP request), then reopens the input.
#include "vdec.h"
#include "vsource.h"

#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/time.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define VQ 5                 // decoded frames buffered ahead of the playhead
#define AUDIO_SECONDS 4      // audio ring capacity (at 3x speed this lasts 1.3 s)
#define STRETCH_CHUNK 1024   // samples fed to the tempo filter at a time
#define MAX_SIDE 1920        // larger videos are scaled down to this width
#define AHEAD_FILE 3.0       // seconds of packets read ahead of the playing position: files
#define AHEAD_NET 90.0       // streams: slow patches and stalls of the network go unnoticed
#define MAX_QUEUED_BYTES (96 << 20)   // whatever the seconds, at most this much is held
#define STALL_SECONDS 6.0    // a read that receives nothing for this long: the connection is dead
#define MAX_FAILURES 4       // failed resumes in a row before the stream counts as broken
#define RESUME_AHEAD 3.0     // a player that ran dry plays again once this much is buffered

// Packets read and not decoded yet, oldest first
typedef struct {
    AVPacket **pkt;
    int cap, head, count;
} PacketQueue;

// How loud the background noise is: the quietest 1% of the last half minute, in 20 ms windows (the
// pauses between words), digital silence left out
#define NF_WINDOWS 1500
#define NF_BINS 80           // 1 dB each, from -80 dB
typedef struct {
    double sum, low;         // the window so far; the low-pass whose rest is the sound above ~80 Hz
    int n;
    signed char last[NF_WINDOWS];   // bins of the latest windows, -1 left out
    int at, bins[NF_BINS], count;
    double set;              // the level the filter was told
} NoiseLevel;

struct VDec {
    char *url;
    VSource *source;         // for seek bar previews
    AVFormatContext *fmt;    // reader thread only (after opening)
    AVCodecContext *vctx, *actx;   // decoder thread only (after opening)
    int vidx, aidx;
    AVRational vtb, atb;
    double start;            // container start time, subtracted from every timestamp
    struct SwsContext *sws;  // decoder thread only
    SwrContext *swr;         // decoder thread only
    int w, h, rate;
    double duration;

    pthread_t reader, decoder;
    bool reader_started, decoder_started;
    atomic_bool abort_io;    // makes blocking network reads return (closing)
    atomic_bool kick;        // makes a blocking read return because a seek wants the reader
    const atomic_bool *cancel;   // the caller's flag for giving up an open in progress
    bool network;            // read from a URL: buffers can run dry while data is on its way
    pthread_mutex_t lock;
    pthread_cond_t wake;     // both threads wait here for space, data, a seek or quit

    // ---- the reader's watch on the connection (reader thread; the interrupt callback runs there)
    bool reading;            // inside av_read_frame
    int64_t io_pos;          // the input's byte position when it last moved
    double io_moved;         // when that was (monotonic s)
    bool stalled;            // the read was given up: nothing arrived for STALL_SECONDS
    int64_t last_dts[2];     // the newest packet queued per stream (0 video, 1 audio): a resumed
                             // read skips what it already has

    // ---- protected by lock
    bool quit, eof, seek_req;
    bool read_done;          // the reader has everything (end of input) or gave up (read_error)
    bool read_idle;          // the reader waits because the queues hold all they may
    bool read_error;         // the input failed before its end (a dropped or expired stream)
    double seek_to, drop_before;
    unsigned serial;         // bumped on every seek; stale data is discarded
    PacketQueue vq_pkts, aq_pkts;
    int64_t queued_bytes;
    double newest_v, newest_a;   // the latest pts read per stream since the last seek
    double last_vpts;        // the frame taken last (the playing position of a silent video)
    long long bytes_read;    // in all, for the read rate
    double kbps;
    int stalls, reopens;
    unsigned char *frames[VQ];
    double fpts[VQ];
    int vq_head, vq_count;
    float *ring;
    int ring_cap, ring_head, ring_count;
    double ring_end;         // pts just after the last buffered sample
    double speed;            // playback rate set by the consumer
    int voice;               // VOICE_* set by the consumer
    bool stretch_reset;      // buffered audio was dropped (seek): restart the tempo filter
    double stretch_lag;      // media seconds taken from the ring but not played yet

    // Voice filters, then the tempo filter (FFmpeg's atempo: faster without raising the pitch), used
    // only by the thread reading audio, while there are voice filters or once the speed is not 1
    AVFilterGraph *graph;
    AVFilterContext *src, *tempo, *sink;
    AVFrame *st_frame;
    double st_speed;         // tempo the filter runs at
    int st_voice;            // voice filters in the graph
    NoiseLevel noise;        // measured while noise is reduced; kept over seeks
    float *st_buf;           // filtered samples not handed out yet
    int st_cap, st_len, st_pos;
    double st_in, st_out;    // media samples fed in / played out since the filter started

    float *conv;             // resampler output, decoder thread only
    int conv_cap;
};

static double mono_s(void) { return av_gettime_relative() / 1e6; }

static int debug_video(void) {
    static int on = -1;
    if (on < 0) on = getenv("ELECTRA_DEBUG_VIDEO") != NULL;
    return on;
}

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

/* ---------------------------------------------------------------- packet queues (under lock) */

static bool pq_push(PacketQueue *q, AVPacket *p) {
    if (q->count == q->cap) {
        int cap = q->cap ? q->cap * 2 : 256;
        AVPacket **grown = malloc(sizeof(AVPacket *) * cap);
        if (!grown) return false;
        for (int i = 0; i < q->count; i++) grown[i] = q->pkt[(q->head + i) % q->cap];
        free(q->pkt);
        q->pkt = grown;
        q->cap = cap;
        q->head = 0;
    }
    q->pkt[(q->head + q->count) % q->cap] = p;
    q->count++;
    return true;
}

static AVPacket *pq_pop(PacketQueue *q) {
    if (!q->count) return NULL;
    AVPacket *p = q->pkt[q->head];
    q->head = (q->head + 1) % q->cap;
    q->count--;
    return p;
}

static void pq_clear(PacketQueue *q) {
    for (AVPacket *p; (p = pq_pop(q));) av_packet_free(&p);
    q->head = 0;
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
        pthread_cond_broadcast(&d->wake);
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
    pthread_cond_broadcast(&d->wake);   // the reader's read-ahead is measured from the ring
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

// Decodes from the packet queues while the frame queue or the audio ring has room. Video and audio
// are decoded independently, so files that store video a second or more ahead of the matching audio
// never stall it.
static void *decode_main(void *arg) {
    VDec *d = arg;
    AVFrame *frame = av_frame_alloc();
    unsigned dec_serial = 0;
    for (;;) {
        pthread_mutex_lock(&d->lock);
        AVPacket *p = NULL;
        AVCodecContext *c = NULL;
        bool flush = false, drain = false;
        for (;;) {
            if (d->quit) break;
            if (d->serial != dec_serial) {   // a seek: the codecs forget what they had
                flush = true;
                break;
            }
            bool vspace = d->vq_count < VQ;
            // keep at least 1/4 s of the audio ring free, so a push never blocks for long
            bool aroom = !d->actx || d->ring_count <= d->ring_cap - d->rate / 4;
            if (vspace && d->vq_pkts.count) {
                p = pq_pop(&d->vq_pkts);
                c = d->vctx;
                break;
            }
            if (aroom && d->aq_pkts.count) {
                p = pq_pop(&d->aq_pkts);
                c = d->actx;
                break;
            }
            if (d->read_done && !d->vq_pkts.count && !d->aq_pkts.count && !d->eof) {
                drain = true;
                break;
            }
            pthread_cond_wait(&d->wake, &d->lock);
        }
        if (d->quit) {
            pthread_mutex_unlock(&d->lock);
            break;
        }
        unsigned serial = flush ? d->serial : dec_serial;
        if (p) {
            d->queued_bytes -= p->size;
            pthread_cond_broadcast(&d->wake);   // the reader may read again
        }
        pthread_mutex_unlock(&d->lock);

        if (flush) {
            avcodec_flush_buffers(d->vctx);
            if (d->actx) avcodec_flush_buffers(d->actx);
            if (d->swr) swr_init(d->swr);   // drop resampler history
            dec_serial = serial;
            continue;
        }
        if (p) {
            decode_packet(d, c, p, frame, serial);
            av_packet_free(&p);
            continue;
        }
        if (drain) {   // everything read is decoded: what the decoders hold comes out
            decode_packet(d, d->vctx, NULL, frame, serial);
            if (d->actx) decode_packet(d, d->actx, NULL, frame, serial);
            pthread_mutex_lock(&d->lock);
            if (d->serial == serial) d->eof = true;
            pthread_mutex_unlock(&d->lock);
        }
    }
    av_frame_free(&frame);
    return NULL;
}

/* ---------------------------------------------------------------- reader thread */

// FFmpeg polls this during blocking I/O: non-zero aborts the operation
static int interrupt_cb(void *arg) {
    VDec *d = arg;
    if (atomic_load(&d->abort_io) || (d->cancel && atomic_load(d->cancel)) || atomic_load(&d->kick)) return 1;
    if (d->reading && d->network && d->fmt && d->fmt->pb) {
        double t = mono_s();
        int64_t pos = d->fmt->pb->pos;
        if (pos != d->io_pos) {
            d->io_pos = pos;
            d->io_moved = t;
        } else if (t - d->io_moved > STALL_SECONDS) {
            d->stalled = true;
            return 1;
        }
    }
    return 0;
}

static bool is_url(const char *path) {
    const char *p = strstr(path, "://");
    return p && strncmp(path, "file://", 7) != 0;
}

static AVFormatContext *open_input(VDec *d, const char *path, int *err) {
    AVFormatContext *fmt = avformat_alloc_context();
    if (!fmt) {
        *err = AVERROR(ENOMEM);
        return NULL;
    }
    fmt->interrupt_callback = (AVIOInterruptCB){ interrupt_cb, d };
    AVDictionary *opts = NULL;
    if (d->network) {
        av_dict_set(&opts, "reconnect", "1", 0);             // resume after a dropped connection
        av_dict_set(&opts, "reconnect_on_network_error", "1", 0);
        av_dict_set(&opts, "reconnect_delay_max", "4", 0);
        av_dict_set(&opts, "rw_timeout", "15000000", 0);     // µs without data: a backstop for the watch above
        // Packets in the file's order. Webex's fragments hold ~30 s of video, then the same 30 s of audio:
        // taken by time, each packet can lie megabytes from the last, a new connection every time
        av_dict_set(&opts, "interleaved_read", "0", 0);
    }
    *err = avformat_open_input(&fmt, path, NULL, &opts);
    av_dict_free(&opts);
    return *err < 0 ? NULL : fmt;   // avformat_open_input frees fmt on failure
}

// Where reading should go on after a failure: the earliest of the streams' newest packets
static double resume_point(VDec *d) {
    pthread_mutex_lock(&d->lock);
    double t = d->newest_v;
    if (d->actx && d->newest_a < t) t = d->newest_a;
    if (!isfinite(t)) t = d->seek_to;
    pthread_mutex_unlock(&d->lock);
    return t < 0 ? 0 : t;
}

static void seek_input(VDec *d, double t) {
    int64_t ts = (int64_t)((t + d->start) * AV_TIME_BASE);
    avformat_seek_file(d->fmt, -1, INT64_MIN, ts, ts, 0);   // nearest keyframe at or before ts
}

// The same input opened anew (a fresh connection), at t. *err: why it could not
static bool reopen_input(VDec *d, double t, int *err) {
    d->reading = false;   // opening has its own timeout (rw_timeout)
    AVFormatContext *fmt = open_input(d, d->url, err);
    if (!fmt) return false;
    bool same = (int)fmt->nb_streams > d->vidx && (d->aidx < 0 || (int)fmt->nb_streams > d->aidx) &&
                fmt->streams[d->vidx]->codecpar->codec_id == d->vctx->codec_id &&
                (d->aidx < 0 || fmt->streams[d->aidx]->codecpar->codec_id == d->actx->codec_id);
    if (!same) {
        avformat_close_input(&fmt);
        *err = AVERROR_INVALIDDATA;
        return false;
    }
    avformat_close_input(&d->fmt);
    d->fmt = fmt;
    seek_input(d, t);
    return true;
}

static void trace(VDec *d, const char *what) {
    if (!debug_video()) return;
    pthread_mutex_lock(&d->lock);
    double pos = d->actx ? d->ring_end - (double)d->ring_count / d->rate : d->last_vpts;
    double newest = d->actx ? d->newest_a : d->newest_v;
    fprintf(stderr, "vdec %.1f %s: at %.1f, read to %.1f (%d+%d packets, %.1f MB), %.0f kB/s, ring %.1f s, frames %d\n", mono_s(), what,
            pos, newest, d->vq_pkts.count, d->aq_pkts.count, d->queued_bytes / 1e6, d->kbps, (double)d->ring_count / d->rate, d->vq_count);
    pthread_mutex_unlock(&d->lock);
}

// Whether the reader should read more: until both streams are read `ahead` seconds past the playing
// position, within MAX_QUEUED_BYTES (under lock)
static bool want_more(VDec *d) {
    if (d->read_done || d->queued_bytes >= MAX_QUEUED_BYTES) return false;
    double ahead = d->network ? AHEAD_NET : AHEAD_FILE;
    double pos = d->actx ? d->ring_end - (double)d->ring_count / d->rate : d->last_vpts;
    if (!isfinite(pos) || pos < d->seek_to) pos = d->seek_to;
    if (d->actx && !(d->newest_a >= pos + ahead)) return true;
    return !(d->newest_v >= pos + ahead);
}

// Waits up to `seconds` for a seek or quit (a pause before trying again)
static void nap(VDec *d, double seconds) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    double until = ts.tv_sec + ts.tv_nsec / 1e9 + seconds;
    ts.tv_sec = (time_t)until;
    ts.tv_nsec = (long)((until - ts.tv_sec) * 1e9);
    pthread_mutex_lock(&d->lock);
    while (!d->quit && !d->seek_req && pthread_cond_timedwait(&d->wake, &d->lock, &ts) == 0) {}
    pthread_mutex_unlock(&d->lock);
}

static bool http_refused(int err) {   // the link is not valid (any more): only a new one helps
    return err == AVERROR_HTTP_BAD_REQUEST || err == AVERROR_HTTP_UNAUTHORIZED || err == AVERROR_HTTP_FORBIDDEN ||
           err == AVERROR_HTTP_NOT_FOUND || err == AVERROR_HTTP_OTHER_4XX;
}

static void *read_main(void *arg) {
    VDec *d = arg;
    AVPacket *pkt = av_packet_alloc();
    int failures = 0;            // failed reads in a row (network)
    bool resumed = false;        // the last failure was answered with a plain seek: next time reopen
    double rate_t = mono_s(), trace_t = rate_t;
    long long rate_bytes = 0;
    d->last_dts[0] = d->last_dts[1] = INT64_MIN;
    for (;;) {
        pthread_mutex_lock(&d->lock);
        for (;;) {
            if (d->quit || d->seek_req) break;
            d->read_idle = !want_more(d) && !d->read_done;
            if (!d->read_idle && !d->read_done) break;
            pthread_cond_wait(&d->wake, &d->lock);
        }
        d->read_idle = false;
        if (d->quit) {
            pthread_mutex_unlock(&d->lock);
            break;
        }
        if (d->seek_req) {
            double t = d->seek_to;
            d->seek_req = false;
            atomic_store(&d->kick, false);
            pthread_mutex_unlock(&d->lock);
            d->last_dts[0] = d->last_dts[1] = INT64_MIN;
            failures = 0;
            resumed = false;
            d->stalled = false;
            seek_input(d, t);   // if the input was left stuck, the next read fails and is resumed
            continue;
        }
        unsigned serial = d->serial;
        pthread_mutex_unlock(&d->lock);

        d->reading = true;
        d->io_pos = d->fmt->pb ? d->fmt->pb->pos : -1;
        d->io_moved = mono_s();
        int r = av_read_frame(d->fmt, pkt);
        d->reading = false;

        double t = mono_s();
        if (debug_video() && t - trace_t >= 2) {
            trace(d, "reading");
            trace_t = t;
        }
        if (t - rate_t >= 1) {
            pthread_mutex_lock(&d->lock);
            d->kbps = (d->bytes_read - rate_bytes) / 1000.0 / (t - rate_t);
            rate_bytes = d->bytes_read;
            pthread_mutex_unlock(&d->lock);
            rate_t = t;
        }

        if (r < 0) {
            if (atomic_load(&d->abort_io)) continue;   // closing
            pthread_mutex_lock(&d->lock);
            bool seeking = d->seek_req || d->serial != serial;
            pthread_mutex_unlock(&d->lock);
            if (seeking) continue;   // the seek kicked the read out
            // the end, unless the input ends long before its duration (a connection closed early)
            double newest = resume_point(d);
            pthread_mutex_lock(&d->lock);
            double furthest = fmax(d->newest_v, d->newest_a);
            pthread_mutex_unlock(&d->lock);
            bool early = r == AVERROR_EOF && d->network && d->duration > 0 && furthest < d->duration - 3;
            if (r == AVERROR_EOF && !early) {
                pthread_mutex_lock(&d->lock);
                d->read_done = true;
                pthread_cond_broadcast(&d->wake);
                pthread_mutex_unlock(&d->lock);
                continue;
            }
            bool stall = d->stalled;
            d->stalled = false;
            if (!d->network || http_refused(r) || ++failures > MAX_FAILURES) {   // broken: someone else must fix it
                if (debug_video()) fprintf(stderr, "vdec: the input failed (%s)\n", av_err2str(r));
                pthread_mutex_lock(&d->lock);
                d->read_error = d->read_done = true;
                pthread_cond_broadcast(&d->wake);
                pthread_mutex_unlock(&d->lock);
                continue;
            }
            if (failures > 1) nap(d, failures - 1);   // a server that keeps failing gets a moment
            pthread_mutex_lock(&d->lock);
            if (stall) d->stalls++;
            d->reopens++;
            pthread_mutex_unlock(&d->lock);
            // A connection that stopped sending gets a new input at once (a seek can land inside what
            // FFmpeg has buffered and keep reading the dead connection). After an error, first a plain
            // seek, which makes a new HTTP request; if reading fails again, a new input.
            bool ok = true;
            int why = 0;
            if (!resumed && !stall) seek_input(d, newest);
            else ok = reopen_input(d, newest, &why);
            resumed = (!resumed && !stall) || !ok;
            if (!ok && http_refused(why)) {   // the server refuses the link (expired): it needs a new one
                if (debug_video()) fprintf(stderr, "vdec: the link is refused (%s)\n", av_err2str(why));
                pthread_mutex_lock(&d->lock);
                d->read_error = d->read_done = true;
                pthread_cond_broadcast(&d->wake);
                pthread_mutex_unlock(&d->lock);
                continue;
            }
            if (debug_video())
                fprintf(stderr, "vdec: %s (%s); %s at %.1f\n", stall ? "the connection stopped sending" : "a read failed", av_err2str(r),
                        !ok ? "could not reopen" : resumed ? "reading again" : "reopened", newest);
            continue;
        }

        int k = pkt->stream_index == d->vidx ? 0 : pkt->stream_index == d->aidx ? 1 : -1;
        // after a resume, the packets already queued come again: skip them
        if (k < 0 || (pkt->dts != AV_NOPTS_VALUE && pkt->dts <= d->last_dts[k])) {
            av_packet_unref(pkt);
            continue;
        }
        failures = 0;
        resumed = false;
        if (pkt->dts != AV_NOPTS_VALUE) d->last_dts[k] = pkt->dts;
        double pts = ts_seconds(d, pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts, k ? d->atb : d->vtb);
        AVPacket *p = av_packet_alloc();
        if (!p) {
            av_packet_unref(pkt);
            continue;
        }
        av_packet_move_ref(p, pkt);
        pthread_mutex_lock(&d->lock);
        if (d->serial == serial && !d->seek_req && pq_push(k ? &d->aq_pkts : &d->vq_pkts, p)) {
            d->queued_bytes += p->size;
            d->bytes_read += p->size;
            if (!isnan(pts)) {
                double *newest = k ? &d->newest_a : &d->newest_v;
                if (!(*newest >= pts)) *newest = pts;
            }
            pthread_cond_broadcast(&d->wake);
            p = NULL;
        }
        pthread_mutex_unlock(&d->lock);
        if (p) av_packet_free(&p);   // read before a seek: not wanted
    }
    av_packet_free(&pkt);
    return NULL;
}

/* ---------------------------------------------------------------- public API */

VDec *vdec_open(const char *path, int audio_rate, char *err, int errlen) { return vdec_open_cancellable(path, audio_rate, NULL, err, errlen); }

VDec *vdec_open_cancellable(const char *path, int audio_rate, const atomic_bool *cancel, char *err, int errlen) {
    av_log_set_level(AV_LOG_ERROR);
    VDec *d = calloc(1, sizeof(*d));
    if (!d) return NULL;
    d->vidx = d->aidx = -1;
    d->rate = audio_rate > 0 ? audio_rate : 48000;
    d->speed = d->st_speed = 1;
    d->newest_v = d->newest_a = -INFINITY;
    pthread_mutex_init(&d->lock, NULL);
    pthread_cond_init(&d->wake, NULL);
    const char *why = NULL;

    d->cancel = cancel;
    d->network = is_url(path);
    d->url = strdup(path);
    if (!d->url) { why = "out of memory"; goto fail; }
    int r;
    d->fmt = open_input(d, path, &r);
    if (!d->fmt) {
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
    d->source = vsource_new(path, d->fmt, d->vidx, d->start, d->duration);   // NULL: previews do without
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
    if (pthread_create(&d->reader, NULL, read_main, d) != 0) { why = "cannot start reader thread"; goto fail; }
    d->reader_started = true;
    if (pthread_create(&d->decoder, NULL, decode_main, d) != 0) { why = "cannot start decoder thread"; goto fail; }
    d->decoder_started = true;
    return d;

fail:
    snprintf(err, errlen, "%s", why);
    vdec_close(d);
    return NULL;
}

void vdec_close(VDec *d) {
    if (!d) return;
    atomic_store(&d->abort_io, true);   // a network read in progress returns now
    pthread_mutex_lock(&d->lock);
    d->quit = true;
    pthread_cond_broadcast(&d->wake);
    pthread_mutex_unlock(&d->lock);
    if (d->reader_started) pthread_join(d->reader, NULL);
    if (d->decoder_started) pthread_join(d->decoder, NULL);
    pq_clear(&d->vq_pkts);
    pq_clear(&d->aq_pkts);
    free(d->vq_pkts.pkt);
    free(d->aq_pkts.pkt);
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
    free(d->url);
    vsource_release(d->source);
    pthread_cond_destroy(&d->wake);
    pthread_mutex_destroy(&d->lock);
    free(d);
}

const char *vdec_url(const VDec *d) { return d->url; }
VSource *vdec_source(const VDec *d) { return d->source; }

/* ---------------------------------------------------------------- preview sources (vsource.h) */

VSource *vsource_new(const char *url, AVFormatContext *fmt, int vidx, double start, double duration) {
    VSource *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    atomic_init(&s->refs, 1);
    s->url = strdup(url);
    s->par = avcodec_parameters_alloc();
    s->duration = duration;
    AVStream *st = fmt->streams[vidx];
    if (!s->url || !s->par || avcodec_parameters_copy(s->par, st->codecpar) < 0) {
        vsource_release(s);
        return NULL;
    }
    int n = avformat_index_get_entries_count(st);
    double tb = av_q2d(st->time_base);
    // A fragmented MP4 (Webex's recordings) only has the frames of the fragments read so far here:
    // taken for the whole list, every later time would show the last of those
    const AVIndexEntry *last = n > 0 ? avformat_index_get_entry(st, n - 1) : NULL;
    if (!last || (duration > 0 && last->timestamp * tb - start < duration - 5)) return s;
    s->kf = malloc(sizeof(VKeyframe) * n);
    for (int i = 0; s->kf && i < n; i++) {
        const AVIndexEntry *e = avformat_index_get_entry(st, i);
        if (!e || !(e->flags & AVINDEX_KEYFRAME) || e->size <= 0 || e->pos < 0) continue;
        double t = e->timestamp * tb - start;
        if (s->nkf && t <= s->kf[s->nkf - 1].t) continue;   // in time order, once each
        s->kf[s->nkf++] = (VKeyframe){ e->pos, e->size, t };
    }
    return s;
}

VSource *vsource_retain(VSource *s) {
    if (s) atomic_fetch_add(&s->refs, 1);
    return s;
}

void vsource_release(VSource *s) {
    if (!s || atomic_fetch_sub(&s->refs, 1) != 1) return;
    free(s->url);
    avcodec_parameters_free(&s->par);
    free(s->kf);
    free(s);
}

int vsource_keyframe_at(const VSource *s, double t) {
    int lo = 0, hi = s->nkf - 1, found = -1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (s->kf[mid].t <= t) {
            found = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return found < 0 && s->nkf ? 0 : found;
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
        d->last_vpts = *pts;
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

static void noise_measure(NoiseLevel *m, const float *s, int frames, int rate) {
    double k = 1 - exp(-2 * M_PI * 80 / rate);
    for (int i = 0; i < frames; i++) {
        double x = (s[i * 2] + s[i * 2 + 1]) / 2;
        m->low += (x - m->low) * k;
        m->sum += (x - m->low) * (x - m->low);
        if (++m->n < rate / 50) continue;
        int bin = (int)floor(10 * log10(m->sum / m->n + 1e-12)) + 80;
        m->sum = 0;
        m->n = 0;
        if (bin < 0) continue;   // digital silence says nothing about the noise
        if (bin >= NF_BINS) bin = NF_BINS - 1;
        if (m->count == NF_WINDOWS) m->bins[(int)m->last[m->at]]--;
        else m->count++;
        m->last[m->at] = (signed char)bin;
        m->bins[bin]++;
        m->at = (m->at + 1) % NF_WINDOWS;
    }
}

// The noise floor for afftdn, in dB: 6 above the noise's level removes it whole and leaves the voice
static double noise_level(const NoiseLevel *m) {
    if (m->count < 50) return -80;   // the first second: nothing is removed yet
    int seen = 0, bin = 0;
    for (; bin < NF_BINS - 1 && (seen += m->bins[bin]) * 100 <= m->count; bin++) {}
    return fmin(-20, bin + 0.5 - 80 + 6);
}

static void noise_follow(VDec *d) {
    double nf = noise_level(&d->noise);
    if (fabs(nf - d->noise.set) < 1) return;
    char arg[32];
    snprintf(arg, sizeof(arg), "%.1f", nf);
    if (avfilter_graph_send_command(d->graph, "noise", "nf", arg, NULL, 0, 0) >= 0) d->noise.set = nf;
}

static void stretch_free(VDec *d) {
    avfilter_graph_free(&d->graph);
    d->src = d->tempo = d->sink = NULL;
    d->st_len = d->st_pos = 0;
    d->st_in = d->st_out = 0;
}

// The filters of each VOICE_*, in the order they are applied
static const struct { int voice; const char *name, *args; } VOICE[] = {
    { VOICE_NOISE, "highpass", "f=80" },             // rumble, below any voice
    { VOICE_NOISE, "afftdn", "nr=12:nf=-80" },       // told the noise level (noise_level): its own tracking hardly works
    { VOICE_CLARITY, "equalizer", "f=250:t=q:w=1:g=-3" },
    { VOICE_CLARITY, "equalizer", "f=3000:t=q:w=1:g=4" },
    { VOICE_LEVEL, "speechnorm", "e=6:p=0.7:l=1" },  // up to 6 times louder, both channels alike
    { VOICE_CLARITY, "alimiter", "limit=0.95:level=false" },
};

// abuffer -> voice filters -> atempo -> aformat (back to interleaved float stereo) -> abuffersink
static bool stretch_build(VDec *d, double speed, int voice) {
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
              avfilter_link(d->tempo, 0, fmt, 0) >= 0 && avfilter_link(fmt, 0, d->sink, 0) >= 0;
    AVFilterContext *last = d->src;
    for (size_t i = 0; ok && i < sizeof(VOICE) / sizeof(VOICE[0]); i++) {
        if (!(voice & VOICE[i].voice)) continue;
        AVFilterContext *f = NULL;
        const AVFilter *type = avfilter_get_by_name(VOICE[i].name);
        if (!type || avfilter_graph_create_filter(&f, type, VOICE[i].voice == VOICE_NOISE ? "noise" : NULL, VOICE[i].args, NULL, d->graph) < 0) continue;   // do without it
        ok = avfilter_link(last, 0, f, 0) >= 0;
        last = f;
    }
    ok = ok && avfilter_link(last, 0, d->tempo, 0) >= 0 && avfilter_graph_config(d->graph, NULL) >= 0;
    if (!ok) stretch_free(d);
    d->st_speed = speed;
    d->st_voice = voice;
    d->noise.set = -80;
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
        if (d->st_voice & VOICE_NOISE) {
            noise_measure(&d->noise, (const float *)f->data[0], n, d->rate);
            noise_follow(d);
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
    int voice = d->voice;
    bool reset = d->stretch_reset;
    d->stretch_reset = false;
    pthread_mutex_unlock(&d->lock);

    if (reset) stretch_free(d);
    if (voice != d->st_voice || (reset && voice)) {
        if (voice || speed != 1) stretch_build(d, speed, voice);
        else stretch_free(d);
        d->st_speed = speed;
        d->st_voice = voice;
    } else if (speed != d->st_speed || (reset && speed != 1)) {
        // change the tempo of the running filter (no gap); start one the first time
        char arg[32];
        snprintf(arg, sizeof(arg), "%.4f", speed);
        bool changed = d->graph && avfilter_graph_send_command(d->graph, "tempo", "tempo", arg, NULL, 0, 0) >= 0;
        if (!changed && speed != 1) stretch_build(d, speed, voice);
        d->st_speed = speed;
    }
    if (!d->graph) {   // as recorded: straight from the ring
        pthread_mutex_lock(&d->lock);
        d->stretch_lag = 0;
        pthread_mutex_unlock(&d->lock);
        return ring_read(d, out, frames);
    }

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

void vdec_set_voice(VDec *d, int filters) {
    pthread_mutex_lock(&d->lock);
    d->voice = filters;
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
    d->last_vpts = t;
    d->vq_count = 0;
    pq_clear(&d->vq_pkts);   // the reader starts again from t
    pq_clear(&d->aq_pkts);
    d->queued_bytes = 0;
    d->newest_v = d->newest_a = -INFINITY;
    d->read_done = false;
    if (d->network) atomic_store(&d->kick, true);   // a read waiting for the network gives way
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

// (under lock) Media time up to which packets are read: the stream that sets the playing position
static double buffered_until(VDec *d) {
    if (d->read_done && !d->read_error) return INFINITY;
    return d->actx ? d->newest_a : d->newest_v;
}

bool vdec_wait_for_data(VDec *d, double clock, bool waiting) {
    if (!d->network) return false;
    pthread_mutex_lock(&d->lock);
    // dry: the clock has nothing to follow (audio leads; a silent video goes by its frames)
    bool more = !d->read_done || d->vq_pkts.count || d->aq_pkts.count;
    bool dry = more && (d->actx ? d->ring_count == 0 : d->vq_count == 0);
    // ready: a few seconds are buffered, or no more will come (the end, a failure, full queues)
    bool ready = !more || d->read_idle || buffered_until(d) >= clock + RESUME_AHEAD;
    pthread_mutex_unlock(&d->lock);
    return waiting ? !ready : dry;
}

double vdec_wait_progress(VDec *d, double clock) {
    pthread_mutex_lock(&d->lock);
    double ahead = buffered_until(d) - clock;
    pthread_mutex_unlock(&d->lock);
    return ahead >= RESUME_AHEAD ? 1 : ahead <= 0 ? 0 : ahead / RESUME_AHEAD;
}

double vdec_buffered_until(VDec *d) {
    pthread_mutex_lock(&d->lock);
    double t = buffered_until(d);
    pthread_mutex_unlock(&d->lock);
    return t;
}

void vdec_stats(VDec *d, VDecStats *out) {
    pthread_mutex_lock(&d->lock);
    double pos = d->actx ? d->ring_end - (double)d->ring_count / d->rate : d->last_vpts;
    double until = buffered_until(d);
    out->ahead = isinf(until) ? (d->duration > pos ? d->duration - pos : 0) : fmax(0, until - pos);
    out->kbps = d->kbps;
    out->stalls = d->stalls;
    out->reopens = d->reopens;
    pthread_mutex_unlock(&d->lock);
}

bool vdec_failed(VDec *d) {
    pthread_mutex_lock(&d->lock);
    bool f = d->read_error;
    pthread_mutex_unlock(&d->lock);
    return f;
}
