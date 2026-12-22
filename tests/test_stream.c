// test_stream.c - Plays a stream in real time, as the player does, and reports how often and how long
// it stopped to wait for the network. Run against tests/slow_http.py (make test-stream).
//
//   test_stream URL SECONDS [--finish] [--max-stops N] [--max-waiting S] [--max-gaps N] [--seek W:T] [--max-seek S] [--fail] [-v]
//
// --finish       the stream must play to its end within SECONDS
// --max-stops    at most N stops to wait for data (after the start)
// --max-waiting  at most S seconds spent waiting in all (after the start)
// --seek W:T     at W seconds of wall time, seek to T (as a click on the seek bar)
// --max-seek S   the first frame after that seek must show within S seconds
// --fail         the stream must end as failed (vdec_failed: a refused link), within SECONDS
// --max-gaps     at most N gaps in the sound while playing (the device asked and got less: the
//                stutter of a player that crawls on with whatever trickles in instead of waiting)
#include "../src/vdec.h"

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

typedef struct {
    VDec *d;
    atomic_bool stop, waiting;
    atomic_int gaps;          // reads that came back short while playing
    atomic_long missing;      // samples missing in them
} Device;

// The sound card: 48000 samples a second by the wall clock (however late a wake-up is), nothing
// while the player waits for data
static void *device(void *arg) {
    Device *a = arg;
    float buf[4800 * 2];
    double last = now();
    while (!atomic_load(&a->stop)) {
        usleep(10000);
        double t = now();
        int want = (int)((t - last) * 48000);
        if (want > 4800) want = 4800;
        last += want / 48000.0;
        if (atomic_load(&a->waiting) || want <= 0) {
            last = t;
            continue;
        }
        int got = vdec_read_audio(a->d, buf, want);
        if (got < want && !vdec_finished(a->d)) {
            atomic_fetch_add(&a->gaps, 1);
            atomic_fetch_add(&a->missing, want - got);
        }
    }
    return NULL;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s URL SECONDS [--finish] [--max-stops N] [--max-waiting S] [-v]\n", argv[0]);
        return 2;
    }
    const char *url = argv[1];
    double limit = atof(argv[2]), max_waiting = -1;
    int max_stops = -1, max_gaps = -1;
    bool finish = false, verbose = false, want_fail = false;
    double seek_wall = -1, seek_to = 0, max_seek = -1, seek_took = -1;
    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "--finish")) finish = true;
        else if (!strcmp(argv[i], "--max-stops") && i + 1 < argc) max_stops = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--max-waiting") && i + 1 < argc) max_waiting = atof(argv[++i]);
        else if (!strcmp(argv[i], "--max-gaps") && i + 1 < argc) max_gaps = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-v")) verbose = true;
        else if (!strcmp(argv[i], "--fail")) want_fail = true;
        else if (!strcmp(argv[i], "--seek") && i + 1 < argc) sscanf(argv[++i], "%lf:%lf", &seek_wall, &seek_to);
        else if (!strcmp(argv[i], "--max-seek") && i + 1 < argc) max_seek = atof(argv[++i]);
    }
    char err[256];
    VDec *d = vdec_open(url, 48000, err, sizeof(err));
    if (!d) {
        printf("FAIL cannot open %s: %s\n", url, err);
        return 1;
    }
    unsigned char *rgba = malloc((size_t)vdec_width(d) * vdec_height(d) * 4);
    Device dev = { .d = d };
    atomic_store(&dev.waiting, true);
    pthread_t th;
    pthread_create(&th, NULL, device, &dev);

    double t0 = now(), clock = 0, last_print = 0, waited = 0, stop_at = 0, pts;
    bool waiting = true, started = false, finished = false, seeking = false;
    double seek_at = 0;
    int stops = 0, frames = 0;
    while (now() - t0 < limit) {
        double t = now() - t0;
        if (seek_wall >= 0 && t >= seek_wall) {   // like the player: the clock jumps, the first frame is forced
            if (verbose) printf("  %6.1f s  seek to %.1f\n", t, seek_to);
            vdec_seek(d, seek_to);
            clock = seek_to;
            seek_wall = -1;
            seeking = true;
            seek_at = t;
        }
        if (seeking) {
            if (vdec_take_frame(d, clock, true, rgba, &pts)) {
                seeking = false;
                seek_took = t - seek_at;
                if (pts > clock) clock = pts;
                if (verbose) printf("  %6.1f s  first frame after the seek, at %.2f, in %.2f s\n", t, pts, seek_took);
            }
            usleep(10000);
            continue;
        }
        if (vdec_failed(d) && want_fail) break;
        bool was = waiting;
        waiting = vdec_wait_for_data(d, clock, waiting);
        atomic_store(&dev.waiting, waiting);
        if (waiting && !was) {   // a stop
            stops++;
            stop_at = t;
            if (verbose) printf("  %6.1f s  stop at %.1f\n", t, clock);
        }
        if (!waiting && was) {
            if (started) waited += t - stop_at;
            else if (verbose) printf("  %6.1f s  started\n", t);
            if (started && verbose) printf("  %6.1f s  playing again after %.1f s\n", t, t - stop_at);
            started = true;
        }
        double ac;
        if (!waiting && vdec_audio_clock(d, &ac)) clock = ac;
        while (vdec_take_frame(d, clock, false, rgba, &pts)) frames++;
        if (vdec_finished(d)) {
            finished = true;
            break;
        }
        if (verbose && t - last_print >= 5) {
            last_print = t;
            VDecStats s;
            vdec_stats(d, &s);
            printf("  %6.1f s  media %.1f  ahead %.1f s  %.0f kB/s  stalls %d  reopened %d%s\n", t, clock, s.ahead, s.kbps, s.stalls,
                   s.reopens, vdec_failed(d) ? "  FAILED" : "");
        }
        usleep(10000);
    }
    if (waiting && started) waited += now() - t0 - stop_at;
    atomic_store(&dev.stop, true);
    pthread_join(th, NULL);
    VDecStats s;
    vdec_stats(d, &s);
    int gaps = atomic_load(&dev.gaps);
    printf("stream: %s after %.1f s, media at %.1f of %.1f s, %d frames, %d stop(s), %.1f s waiting, %d gap(s) in the sound "
           "(%.1f s), %d stall(s), %d reopen(s)\n",
           finished ? "finished" : vdec_failed(d) ? "FAILED" : "stopped", now() - t0, clock, vdec_duration(d), frames, stops, waited, gaps,
           atomic_load(&dev.missing) / 48000.0, s.stalls, s.reopens);
    bool failed = vdec_failed(d);
    vdec_close(d);
    free(rgba);
    int bad = 0;
    if (finish && !finished) { printf("FAIL did not play to the end\n"); bad++; }
    if (want_fail && !failed) { printf("FAIL the stream did not count as failed\n"); bad++; }
    if (max_seek >= 0 && !(seek_took >= 0 && seek_took <= max_seek)) { printf("FAIL the seek took %.2f s (at most %.2f)\n", seek_took, max_seek); bad++; }
    if (max_stops >= 0 && stops > max_stops) { printf("FAIL %d stops (at most %d)\n", stops, max_stops); bad++; }
    if (max_gaps >= 0 && gaps > max_gaps) { printf("FAIL %d gaps in the sound (at most %d)\n", gaps, max_gaps); bad++; }
    if (max_waiting >= 0 && waited > max_waiting) { printf("FAIL %.1f s waiting (at most %.1f)\n", waited, max_waiting); bad++; }
    return bad != 0;
}
