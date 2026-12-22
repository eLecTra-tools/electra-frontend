// test_thumb.c - How long seek bar previews take: asks for pictures at given times, one after the
// other as a pointer resting on the bar would, and reports when each arrives.
//
//   test_thumb URL T1 T2 ... [--max S]    (--max: every picture within S seconds)
#include "../src/vdec.h"
#include "../src/vthumb.h"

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

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s URL T1 T2 ... [--max S]\n", argv[0]);
        return 2;
    }
    double max = -1;
    char err[256];
    VDec *d = vdec_open(argv[1], 48000, err, sizeof(err));   // as the player: its index tells where keyframes are
    if (!d) {
        printf("FAIL cannot open %s: %s\n", argv[1], err);
        return 1;
    }
    VThumb *t = vthumb_new(320);
    static unsigned char buf[320 * 640 * 4];
    double total = 0;
    int bad = 0, n = 0;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--max") && i + 1 < argc) {
            max = atof(argv[++i]);
            continue;
        }
        // the exact picture: one this wide (a storyboard picture is smaller) from near the time asked
        double want = atof(argv[i]), at = -1, t0 = now(), first = -1;
        int w = 0, h;
        unsigned pic = 0;
        bool got = false;
        while (now() - t0 < 30) {
            if (vthumb_get(t, vdec_source(d), want, &pic, &at, buf, sizeof(buf), &w, &h)) {
                if (first < 0) first = now() - t0;
                if ((got = w == 320)) break;
            }
            usleep(5000);
        }
        double took = now() - t0;
        printf("  %6.0f s: %s in %.2f s (frame at %.1f)%s\n", want, got ? "picture" : "NOTHING", took, at,
               first >= 0 && first < took - 0.01 ? " - a storyboard picture before it" : "");
        total += took;
        n++;
        if (!got || (max >= 0 && took > max)) bad++;
    }
    printf("thumb: %d pictures, %.2f s on average%s\n", n, n ? total / n : 0, bad ? ", too slow or missing" : "");
    vthumb_free(t);
    vdec_close(d);
    return bad != 0;
}
