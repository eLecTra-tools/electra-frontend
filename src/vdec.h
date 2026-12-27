// vdec.h - Threaded FFmpeg decoder: RGBA video frames + interleaved stereo float audio
//
// A reader thread demuxes into packet queues (for a stream, up to a minute and a half ahead, so a
// slow patch of network goes unnoticed), and a decoder thread decodes from them into a small frame
// queue and an audio ring buffer. The consumer pulls frames by presentation time and audio samples
// from any thread (typically the audio callback). No raylib dependency.
//
// A stream whose connection stops sending (no bytes for a few seconds) is resumed where it was,
// then reopened; only when that fails too, or the server refuses the link (expired), does it count
// as failed. ELECTRA_DEBUG_VIDEO=1 traces the reader on stderr.
#ifndef ELECTRA_VDEC_H
#define ELECTRA_VDEC_H

#include <stdatomic.h>
#include <stdbool.h>

typedef struct VDec VDec;

// path may be a file or a URL (http/https streams)
VDec *vdec_open(const char *path, int audio_rate, char *err, int errlen);
// The same; setting *cancel from another thread makes an open in progress fail at once
VDec *vdec_open_cancellable(const char *path, int audio_rate, const atomic_bool *cancel, char *err, int errlen);
void vdec_close(VDec *d);

int vdec_width(const VDec *d);
int vdec_height(const VDec *d);
double vdec_duration(const VDec *d);
bool vdec_has_audio(const VDec *d);

// Drops queued frames with pts <= clock and copies the newest of them into rgba
// (width*height*4 bytes). With `force`, the oldest queued frame is returned even
// if it is in the future (used to show the first frame after a seek).
bool vdec_take_frame(VDec *d, double clock, bool force, unsigned char *rgba, double *pts);

// Reads up to `frames` stereo frames; returns how many were available. Always from the same
// thread (the audio callback): at speeds other than 1 the samples go through a tempo filter that
// thread owns.
int vdec_read_audio(VDec *d, float *out, int frames);
// Playback rate of the audio read above (0.5..100); the pitch stays the same. Takes effect on the
// next read, without a gap.
void vdec_set_speed(VDec *d, double speed);
// Makes a voice easier to follow, in the audio read above: any of these together (0: as recorded)
enum {
    VOICE_NOISE = 1,         // less steady background noise (fans, hiss, hum)
    VOICE_LEVEL = 2,         // quiet speech brought up to the level of loud speech
    VOICE_CLARITY = 4        // less boom, more of the consonants
};
void vdec_set_voice(VDec *d, int filters);
// Presentation time of the next audio sample; false while the buffer is empty.
// Drops buffered audio before `until`: keeps the decoder going for a video playing silently.
void vdec_skip_audio(VDec *d, double until);
bool vdec_audio_clock(VDec *d, double *t);

void vdec_seek(VDec *d, double t);
bool vdec_finished(VDec *d);   // decoder reached the end and every buffer is drained
bool vdec_starved(VDec *d);    // a stream with nothing decoded: waiting for the network (or a new link)
bool vdec_failed(VDec *d);     // the input broke before its end (network error, expired link)

// Whether a player should hold its clock to wait for the network, given whether it was waiting:
// it starts waiting when a stream runs dry (no audio left, or no frame for a silent video) and
// plays again once a few seconds are buffered (or nothing more is coming), so that it pauses once
// rather than stuttering on whatever trickles in. Always false for files.
bool vdec_wait_for_data(VDec *d, double clock, bool waiting);
// 0..1 of the data a waiting player waits for
double vdec_wait_progress(VDec *d, double clock);
// Media time up to which data is read (INFINITY once the whole input is in)
double vdec_buffered_until(VDec *d);
const char *vdec_url(const VDec *d);
struct VSource;
struct VSource *vdec_source(const VDec *d);   // for seek bar previews (vsource.h): retain it to keep it

typedef struct {
    double ahead;            // seconds read ahead of the playing position
    double kbps;             // kilobytes a second read lately (streams)
    int stalls;              // times the connection stopped sending
    int reopens;             // times the stream was resumed or reopened after a stall or error
} VDecStats;
void vdec_stats(VDec *d, VDecStats *out);

#endif
