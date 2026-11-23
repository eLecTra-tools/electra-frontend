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
} Resampler;

void rs_add(Resampler *r, double t, double dx, double dy);   // an event that happened at time t
void rs_take(Resampler *r, double now, double *dx, double *dy);   // the motion for a frame at `now`
bool rs_pending(const Resampler *r);   // received motion not handed out yet

#endif
