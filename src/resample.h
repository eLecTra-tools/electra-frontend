// resample.h - Turns irregularly timed scroll events into evenly spaced motion per frame
//
// Trackpad events don't line up with the display: macOS sends finger events at the trackpad's own
// rate and momentum events at ~60 Hz, while frames run at 120 Hz on ProMotion. Summing whatever
// arrived since the last frame makes the content move 0, 1 or 2 events' worth per frame (judder).
// Instead the scroll position is treated as a function of the events' own timestamps and sampled
// at each frame, slightly in the past so there is always an event on both sides to interpolate
// between. Nothing is ever lost: the output catches up with the input once events stop.
#ifndef ELECTRA_RESAMPLE_H
#define ELECTRA_RESAMPLE_H

#include <stdbool.h>

#define RS_HIST 32

typedef struct {
    double t[RS_HIST], x[RS_HIST], y[RS_HIST];   // event times and cumulative position after them
    int head, n;                                 // ring of the most recent events
    double cx, cy;                               // everything received
    double ox, oy;                               // everything handed out
    double lag;                                  // how far in the past to sample (seconds)
    double waited;                               // longest a frame has waited past the newest event
} Resampler;

void rs_add(Resampler *r, double t, double dx, double dy);   // an event that happened at time t
void rs_take(Resampler *r, double now, double *dx, double *dy);   // the motion for a frame at `now`
bool rs_pending(const Resampler *r);   // received motion not handed out yet

// The time a frame will be shown, for sampling motion. Frames are shown one per display refresh, but
// the loop does not start them evenly: with OpenGL on macOS the buffer swap returns early or late,
// so starts come e.g. 5 and 12 ms apart at 120 Hz. Sampling at the start time would move content by
// 0.6x and 1.4x of a refresh in turn. This clock advances by whole refresh periods instead, slowly
// pulled toward the real start times, and starts over after idle gaps.
// Frames can also start faster than the display refreshes: at 60 Hz macOS lets two through per
// refresh. The steps are then the frames' average spacing, or the clock would run ahead. It never
// goes back: the content would jump against the scroll.
#define FC_GAPS 8
typedef struct {
    double t;   // the last frame's time (0: not started)
    double last;   // the last real start time
    double gaps[FC_GAPS];   // the latest spacings of the starts
    int head;
} FrameClock;

// Once per frame, with the real time and the display's refresh period; returns the frame's time
double fc_tick(FrameClock *c, double now, double period);

#endif
