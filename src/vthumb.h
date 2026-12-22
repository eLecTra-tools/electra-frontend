// vthumb.h - Small pictures of a video at given times, for the seek bar's preview
//
// A thread with its own FFmpeg input (a file, or a stream's link: a second connection) seeks to the
// keyframe at or before the time asked and decodes only that frame, scaled to a fixed width. Only
// the newest request is served; streams wait until the pointer rests a moment. Pictures are cached
// by time (a few seconds apart), so going back over the bar shows them at once. No raylib.
#ifndef ELECTRA_VTHUMB_H
#define ELECTRA_VTHUMB_H

#include <stdbool.h>

typedef struct VThumb VThumb;

VThumb *vthumb_new(int width);   // pictures this many pixels wide
void vthumb_free(VThumb *t);     // makes a read in progress give up, and waits for it

// Asks for the picture of `url` at `seconds`. True when one for that time is cached. If the frame
// it shows is not *at (the caller's current picture), it is copied into out (when it fits in
// out_cap bytes, RGBA) with its size, and *at becomes the frame's time.
bool vthumb_get(VThumb *t, const char *url, double seconds, double *at, unsigned char *out, int out_cap, int *w, int *h);

#endif
