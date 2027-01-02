// video.h - Video playback on top of vdec: raylib texture, audio output and A/V clock
#ifndef ELECTRA_VIDEO_H
#define ELECTRA_VIDEO_H

#include "raylib.h"
#include "vdec.h"
#include <stdbool.h>

typedef struct Video Video;

// One shared audio stream; only the most recently played video is audible
void video_audio_init(bool muted);   // muted: played as usual, but not heard
void video_audio_shutdown(void);

Video *video_open(const char *path, char *err, int errlen);
// Opening in two steps, for streams: the decoder (slow, any thread), then the Video (main thread).
// `path` identifies the video (history, tabs); the decoder may read from a different, temporary URL.
VDec *video_open_decoder(const char *url, const atomic_bool *cancel, char *err, int errlen);
Video *video_wrap(VDec *dec, const char *path, const char *title);
// Continues the same video from another decoder (a stream reopened with a fresh link) at t
void video_replace_decoder(Video *v, VDec *dec, double t);
void video_close(Video *v);

void video_update(Video *v);   // every frame, for every open video
void video_draw(Video *v, Rectangle area);   // letterboxed frame
Rectangle video_picture_rect(const Video *v, Rectangle area);   // where video_draw puts the frame
// The part `region` of the frame (0..1 of its width and height), letterboxed in area and enlarged
// with bicubic filtering when the GPU can (video_region_sharp). Returns where it went.
// enhance: its levels stretched (1% of the pixels black, 1% white) and sharpened, for a faint board.
Rectangle video_draw_region(Video *v, Rectangle region, Rectangle area, bool enhance);
bool video_region_sharp(void);

const char *video_path(const Video *v);
const char *video_title(const Video *v);
int video_width(const Video *v);
int video_height(const Video *v);
double video_time(const Video *v);
double video_duration(const Video *v);
bool video_playing(const Video *v);
bool video_seeking(const Video *v);   // waiting for the first frame after a seek
bool video_buffering(const Video *v); // a stream is waiting for the network
double video_buffer_progress(const Video *v);   // 0..1 of what a waiting stream waits for
double video_buffered_until(const Video *v);    // media time read so far (INFINITY: all of it)
void video_stats(const Video *v, VDecStats *out, int *stops);   // the network, and how often it waited
const char *video_url(const Video *v);          // what the decoder reads (a stream's current link)
// A small picture of the video near t, for the seek bar: true once one is ready (asked for in the
// background, kept a while); *tex belongs to the video, *at is the time of the frame it shows
bool video_preview(Video *v, double t, Texture2D *tex, double *at);
bool video_failed(const Video *v);    // a stream broke (network error or expired link)
bool video_has_audio(const Video *v);

void video_play(Video *v);
void video_pause(Video *v);
void video_seek(Video *v, double t);
double video_speed(const Video *v);
void video_set_speed(Video *v, double speed);   // 0.5..4; audio is time-stretched, not pitched up
int video_voice(const Video *v);
void video_set_voice(Video *v, int filters);    // VOICE_* (vdec.h)
float video_volume(const Video *v);
void video_set_volume(Video *v, float volume);

#endif
