// vthumb.h - Small pictures of a video at given times, for the seek bar's preview
//
// A thread reads the keyframe at or before the time asked, straight from where the video's index
// (vsource.h) says it is (for a stream: one bounded request, no second download of the index), and
// decodes just that picture. Pictures are cached by keyframe, so the whole stretch up to the next
// one shows at once. Only the newest request is served; one the pointer has already left is given
// up. Once previews are asked for, a storyboard of smaller pictures spread over the video fills in
// the background (when no request waits), and stands in for a picture not read yet. An input
// without an index is opened again and searched instead. No raylib.
#ifndef ELECTRA_VTHUMB_H
#define ELECTRA_VTHUMB_H

#include <stdbool.h>

struct VSource;
typedef struct VThumb VThumb;

VThumb *vthumb_new(int width);   // pictures this many pixels wide (the storyboard's are smaller)
void vthumb_free(VThumb *t);     // makes a read in progress give up, and waits for it

// Asks for the picture of `src` at `seconds`. True when one is there: the exact one, or meanwhile
// the storyboard's nearest. If it is not picture *pic (the caller's current one, 0 none), it is
// copied into out (when it fits in out_cap bytes, RGBA) with its size, *pic its id and *at the
// time of its frame.
bool vthumb_get(VThumb *t, struct VSource *src, double seconds, unsigned *pic, double *at, unsigned char *out, int out_cap, int *w,
                int *h);

// Starts filling the storyboard of src in the background (before any preview is asked for)
void vthumb_prefetch(VThumb *t, struct VSource *src);

#endif
