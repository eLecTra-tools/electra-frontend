// vdec.h - Threaded FFmpeg decoder: RGBA video frames + interleaved stereo float audio
//
// A background thread demuxes and decodes into a small frame queue and an audio
// ring buffer. The consumer pulls frames by presentation time and audio samples
// from any thread (typically the audio callback). No raylib dependency.
#ifndef ELECTRA_VDEC_H
#define ELECTRA_VDEC_H

#include <stdbool.h>

typedef struct VDec VDec;

VDec *vdec_open(const char *path, int audio_rate, char *err, int errlen);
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
// Presentation time of the next audio sample; false while the buffer is empty.
// Drops buffered audio before `until`: keeps the decoder going for a video playing silently.
void vdec_skip_audio(VDec *d, double until);
bool vdec_audio_clock(VDec *d, double *t);

void vdec_seek(VDec *d, double t);
bool vdec_finished(VDec *d);   // decoder reached the end and every buffer is drained

#endif
