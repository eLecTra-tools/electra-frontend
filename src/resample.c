// resample.c - Resampling of scroll events to the frame clock (see resample.h)
#include "resample.h"

#include <math.h>

#define GAP 0.1           // seconds without events that start a new gesture
#define MIN_LAG 0.004
#define MAX_LAG 0.030
#define FIRST_STEP (1.0 / 120)   // assumed spacing before the first event of a gesture

static int idx(const Resampler *r, int k) { return (r->head - k + RS_HIST) % RS_HIST; }   // k = 0: newest

static void push(Resampler *r, double t) {
    r->head = (r->head + 1) % RS_HIST;
    if (r->n < RS_HIST) r->n++;
    r->t[r->head] = t;
    r->x[r->head] = r->cx;
    r->y[r->head] = r->cy;
}

void rs_add(Resampler *r, double t, double dx, double dy) {
    if (r->n == 0 || t - r->t[r->head] > GAP) {
        // a new gesture: start from rest one step before the event, and hand out whatever is left
        r->n = 0;
        r->ox = r->cx;
        r->oy = r->cy;
        push(r, t - FIRST_STEP);
    }
    if (t < r->t[r->head]) t = r->t[r->head];   // never let time run backwards
    r->cx += dx;
    r->cy += dy;
    if (t == r->t[r->head] && r->n > 1) {   // same timestamp: merge into the newest event
        r->x[r->head] = r->cx;
        r->y[r->head] = r->cy;
    } else {
        push(r, t);
    }
}

void rs_take(Resampler *r, double now, double *dx, double *dy) {
    *dx = *dy = 0;
    if (r->n == 0) return;
    double newest = r->t[r->head], age = now - newest;
    // Sample as far back as events have been arriving late (spacing plus delivery delay), so the
    // sample point nearly always falls between two received events. The lag must stay steady:
    // any change shifts the sample points and shows up as a speed change. So it rises at once
    // when events turn out later than allowed (no worse than holding still), then shrinks slowly.
    if (age >= 0 && age < GAP) r->lag = fmax(r->lag * 0.9995, age + 0.002);
    double lag = fmin(fmax(r->lag, MIN_LAG), MAX_LAG);
    double s = now - lag, px, py;
    if (s >= newest) {
        px = r->cx;
        py = r->cy;
    } else {
        int k = 0;
        while (k + 1 < r->n && r->t[idx(r, k + 1)] > s) k++;
        int b = idx(r, k), a = idx(r, k + 1 < r->n ? k + 1 : k);
        if (a == b || s <= r->t[a]) {
            px = r->x[a];
            py = r->y[a];
        } else {
            double f = (s - r->t[a]) / (r->t[b] - r->t[a]);
            px = r->x[a] + (r->x[b] - r->x[a]) * f;
            py = r->y[a] + (r->y[b] - r->y[a]) * f;
        }
    }
    *dx = px - r->ox;
    *dy = py - r->oy;
    r->ox = px;
    r->oy = py;
}

bool rs_pending(const Resampler *r) { return fabs(r->cx - r->ox) > 0.01 || fabs(r->cy - r->oy) > 0.01; }
