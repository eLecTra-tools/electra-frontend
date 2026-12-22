// vsource.h - What a seek bar preview needs to know of a video: its address, how to decode its
// pictures, and where its keyframes are in the file
//
// The decoder fills it when it opens the input (an MP4 lists every keyframe's place and size in its
// index), so a preview reads just one keyframe's bytes, with one bounded request for a stream,
// instead of opening the input a second time (which for a long recording means downloading its
// index again). Shared between threads by reference counting; read-only once made.
#ifndef ELECTRA_VSOURCE_H
#define ELECTRA_VSOURCE_H

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <stdatomic.h>
#include <stdbool.h>

typedef struct {
    int64_t pos;             // byte offset in the file
    int size;
    double t;                // seconds (decoding time)
} VKeyframe;

typedef struct VSource {
    atomic_int refs;
    char *url;
    AVCodecParameters *par;  // the video stream's
    VKeyframe *kf;           // by time; none: the index does not cover the whole video (a fragmented
    int nkf;                 // MP4, as Webex's, lists its frames fragment by fragment) or there is none
    bool fragments;          // kf are fragments starting with a keyframe (vthumb reads their list)
    unsigned track;          // ...of this track
    double duration;
} VSource;

// From an opened input's video stream (before any thread reads from it)
VSource *vsource_new(const char *url, AVFormatContext *fmt, int vidx, double start, double duration);
VSource *vsource_retain(VSource *s);
void vsource_release(VSource *s);
// The keyframe at or before t (-1 none)
int vsource_keyframe_at(const VSource *s, double t);

#endif
