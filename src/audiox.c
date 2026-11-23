// audiox.c - A video's sound as whisper's WAV (see audiox.h)
#include "audiox.h"

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libswresample/swresample.h>

#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RATE 16000

struct AudioJob {
    char src[4096], wav[2048];
    pthread_t thread;
    atomic_bool cancel;
    atomic_int state;        // 0 working, 1 done, -1 failed
    atomic_int permille;     // progress, -1 unknown
    char err[256];           // written before state becomes -1
};

static int interrupt_cb(void *arg) { return atomic_load(&((AudioJob *)arg)->cancel); }

static void put_le(uint8_t *p, uint32_t v, int n) {
    for (int i = 0; i < n; i++) p[i] = (uint8_t)(v >> (8 * i));
}

static void wav_header(uint8_t h[44], uint32_t data_bytes) {
    memcpy(h, "RIFF", 4);
    put_le(h + 4, 36 + data_bytes, 4);
    memcpy(h + 8, "WAVEfmt ", 8);
    put_le(h + 16, 16, 4);
    put_le(h + 20, 1, 2);              // PCM
    put_le(h + 22, 1, 2);              // mono
    put_le(h + 24, RATE, 4);
    put_le(h + 28, RATE * 2, 4);       // bytes per second
    put_le(h + 32, 2, 2);              // block align
    put_le(h + 34, 16, 2);             // bits
    memcpy(h + 36, "data", 4);
    put_le(h + 40, data_bytes, 4);
}

static const char *run(AudioJob *j, const char *part) {
    AVFormatContext *fmt = avformat_alloc_context();
    AVCodecContext *dec = NULL;
    SwrContext *swr = NULL;
    AVPacket *pkt = av_packet_alloc();
    AVFrame *frame = av_frame_alloc();
    FILE *out = NULL;
    const char *why = NULL;
    uint32_t bytes = 0;
    int16_t *buf = NULL;
    int bufcap = 0;
    if (!fmt || !pkt || !frame) {
        why = "out of memory";
        goto done;
    }
    fmt->interrupt_callback = (AVIOInterruptCB){ interrupt_cb, j };
    AVDictionary *opts = NULL;
    bool network = strstr(j->src, "://") != NULL;
    if (network) {   // ride out short network drops, as the player does
        av_dict_set(&opts, "reconnect", "1", 0);
        av_dict_set(&opts, "reconnect_on_network_error", "1", 0);
        av_dict_set(&opts, "reconnect_delay_max", "4", 0);
        av_dict_set(&opts, "rw_timeout", "20000000", 0);
    }
    int rc = avformat_open_input(&fmt, j->src, NULL, &opts);
    av_dict_free(&opts);
    if (rc < 0) {
        fmt = NULL;   // freed by avformat_open_input
        why = atomic_load(&j->cancel) ? "cancelled" : network ? "cannot connect to the stream" : "cannot open the file";
        goto done;
    }
    if (avformat_find_stream_info(fmt, NULL) < 0) {
        why = "cannot read the recording";
        goto done;
    }
    const AVCodec *codec = NULL;
    int idx = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, &codec, 0);
    if (idx < 0 || !codec) {
        why = "the recording has no sound";
        goto done;
    }
    for (unsigned i = 0; i < fmt->nb_streams; i++)
        if ((int)i != idx) fmt->streams[i]->discard = AVDISCARD_ALL;
    AVStream *st = fmt->streams[idx];
    if (!(dec = avcodec_alloc_context3(codec)) || avcodec_parameters_to_context(dec, st->codecpar) < 0 || avcodec_open2(dec, codec, NULL) < 0) {
        why = "cannot decode the sound";
        goto done;
    }
    AVChannelLayout mono = AV_CHANNEL_LAYOUT_MONO;
    if (swr_alloc_set_opts2(&swr, &mono, AV_SAMPLE_FMT_S16, RATE, &dec->ch_layout, dec->sample_fmt, dec->sample_rate, 0, NULL) < 0 ||
        swr_init(swr) < 0) {
        why = "cannot convert the sound";
        goto done;
    }
    if (!(out = fopen(part, "wb"))) {
        why = "cannot write the audio file";
        goto done;
    }
    uint8_t header[44];
    wav_header(header, 0);
    fwrite(header, 1, sizeof(header), out);
    double duration = fmt->duration > 0 ? fmt->duration / (double)AV_TIME_BASE : 0;
    double tb = av_q2d(st->time_base), start = st->start_time != AV_NOPTS_VALUE ? st->start_time * tb : 0;

    bool eof = false;
    while (!why) {
        if (atomic_load(&j->cancel)) {
            why = "cancelled";
            break;
        }
        if (!eof) {
            int r = av_read_frame(fmt, pkt);
            if (r == AVERROR_EOF) {
                eof = true;
                avcodec_send_packet(dec, NULL);
            } else if (r < 0) {
                why = atomic_load(&j->cancel) ? "cancelled" : "the stream stopped";
                break;
            } else {
                if (pkt->stream_index == idx) {
                    if (duration > 0 && pkt->pts != AV_NOPTS_VALUE)
                        atomic_store(&j->permille, (int)(1000 * fmin(1, fmax(0, (pkt->pts * tb - start) / duration))));
                    avcodec_send_packet(dec, pkt);
                }
                av_packet_unref(pkt);
            }
        }
        for (;;) {
            int r = avcodec_receive_frame(dec, frame);
            if (r == AVERROR(EAGAIN)) break;
            if (r < 0) goto drained;   // end of the stream (or a broken one)
            int need = swr_get_out_samples(swr, frame->nb_samples);
            if (need > bufcap) {
                int16_t *grown = realloc(buf, sizeof(int16_t) * need);
                if (!grown) {
                    why = "out of memory";
                    break;
                }
                buf = grown;
                bufcap = need;
            }
            uint8_t *o[1] = { (uint8_t *)buf };
            int n = swr_convert(swr, o, need, (const uint8_t **)frame->extended_data, frame->nb_samples);
            av_frame_unref(frame);
            if (n > 0 && fwrite(buf, sizeof(int16_t), n, out) != (size_t)n) why = "cannot write the audio file (disk full?)";
            bytes += n > 0 ? (uint32_t)n * 2 : 0;
        }
        continue;
    drained:
        if (eof) break;
    }
    if (!why) {   // what the resampler still holds
        int need = swr_get_out_samples(swr, 0);
        int16_t *grown = need > 0 ? realloc(buf, sizeof(int16_t) * need) : NULL;
        if (grown) {
            buf = grown;
            uint8_t *o[1] = { (uint8_t *)buf };
            int n = swr_convert(swr, o, need, NULL, 0);
            if (n > 0) {
                fwrite(buf, sizeof(int16_t), n, out);
                bytes += (uint32_t)n * 2;
            }
        }
        if (bytes == 0) why = "the recording has no sound";
        else {
            wav_header(header, bytes);
            if (fseek(out, 0, SEEK_SET) != 0 || fwrite(header, 1, sizeof(header), out) != sizeof(header)) why = "cannot write the audio file";
        }
    }
done:
    if (out && fclose(out) != 0 && !why) why = "cannot write the audio file";
    free(buf);
    swr_free(&swr);
    avcodec_free_context(&dec);
    if (fmt) avformat_close_input(&fmt);
    av_packet_free(&pkt);
    av_frame_free(&frame);
    return why;
}

static void *job_main(void *arg) {
    AudioJob *j = arg;
    char part[2100];
    snprintf(part, sizeof(part), "%s.part", j->wav);
    const char *why = run(j, part);
    if (!why && rename(part, j->wav) != 0) why = "cannot write the audio file";
    if (why) {
        remove(part);
        snprintf(j->err, sizeof(j->err), "%s", why);
        atomic_store(&j->state, -1);
    } else {
        atomic_store(&j->permille, 1000);
        atomic_store(&j->state, 1);
    }
    return NULL;
}

static void network_init(void) { avformat_network_init(); }

AudioJob *audiox_start(const char *src, const char *wav) {
    AudioJob *j = calloc(1, sizeof(*j));
    if (!j) return NULL;
    snprintf(j->src, sizeof(j->src), "%s", src);
    snprintf(j->wav, sizeof(j->wav), "%s", wav);
    atomic_init(&j->cancel, false);
    atomic_init(&j->state, 0);
    atomic_init(&j->permille, -1);
    static pthread_once_t net = PTHREAD_ONCE_INIT;
    pthread_once(&net, network_init);
    if (pthread_create(&j->thread, NULL, job_main, j) != 0) {
        free(j);
        return NULL;
    }
    return j;
}

int audiox_poll(AudioJob *j, double *progress, char *err, int errlen) {
    int st = atomic_load(&j->state);
    int pm = atomic_load(&j->permille);
    if (progress) *progress = pm < 0 ? -1 : pm / 1000.0;
    if (st < 0 && err) snprintf(err, errlen, "%s", j->err);
    return st;
}

void audiox_free(AudioJob *j) {
    if (!j) return;
    atomic_store(&j->cancel, true);
    pthread_join(j->thread, NULL);
    free(j);
}
