// test_vdec.c - Headless checks for the threaded video decoder (run under ASan/TSan too)
#include "../src/vdec.h"

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static int failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

typedef struct {
    VDec *d;
    atomic_bool stop;
    atomic_long frames_read;
} AudioReader;

// Plays the role of the audio device callback, at the same 4x speed as the test clock
static void *audio_thread(void *arg) {
    AudioReader *a = arg;
    float buf[1920 * 2];
    while (!atomic_load(&a->stop)) {
        atomic_fetch_add(&a->frames_read, vdec_read_audio(a->d, buf, 1920));
        usleep(10000);
    }
    return NULL;
}

static void test_playback(const char *path) {
    char err[256];
    VDec *d = vdec_open(path, 48000, err, sizeof(err));
    CHECK(d != NULL);
    if (!d) { printf("  open failed: %s\n", err); return; }
    CHECK(vdec_width(d) == 320 && vdec_height(d) == 240);
    CHECK(fabs(vdec_duration(d) - 4.0) < 0.2);
    CHECK(vdec_has_audio(d));

    unsigned char *rgba = malloc(320 * 240 * 4);
    AudioReader a = { .d = d };
    pthread_t th;
    pthread_create(&th, NULL, audio_thread, &a);

    // advance a clock 4x faster than real time and pull frames by it
    double clock = 0, last_pts = -1, pts;
    int frames = 0;
    bool monotonic = true;
    for (int step = 0; step < 400 && clock < 4.2; step++) {
        if (vdec_take_frame(d, clock, false, rgba, &pts)) {
            if (pts <= last_pts) monotonic = false;
            last_pts = pts;
            frames++;
        }
        clock += 0.04;
        usleep(10000);
    }
    CHECK(monotonic);
    CHECK(frames > 50);
    CHECK(last_pts > 3.8);

    // accurate seek: the first frame shown is the one at the target
    vdec_seek(d, 2.0);
    bool got = false;
    for (int i = 0; i < 300 && !got; i++) {
        got = vdec_take_frame(d, 2.0, true, rgba, &pts);
        if (!got) usleep(5000);
    }
    CHECK(got);
    CHECK(pts >= 1.96 && pts < 2.1);
    double ac = -1;
    for (int i = 0; i < 300 && !vdec_audio_clock(d, &ac); i++) usleep(5000);
    CHECK(ac >= 1.9 && ac < 2.6);

    // play to the end
    clock = 2.0;
    for (int i = 0; i < 600 && !vdec_finished(d); i++) {
        vdec_take_frame(d, clock, false, rgba, &pts);
        clock += 0.04;
        usleep(5000);
    }
    atomic_store(&a.stop, true);
    pthread_join(th, NULL);
    // the audio reader stops early, so drain what is left before checking the end state
    float sink[4096 * 2];
    for (int i = 0; i < 400 && !vdec_finished(d); i++) {
        vdec_read_audio(d, sink, 4096);
        vdec_take_frame(d, 1e9, false, rgba, &pts);
        usleep(5000);
    }
    CHECK(vdec_finished(d));
    CHECK(atomic_load(&a.frames_read) > 48000);   // received over a second of audio

    vdec_close(d);
    free(rgba);
}

// The player's clock follows the audio device, so frames are only taken once their audio has been
// played. Files that store video ahead of the matching audio (common: encoder lookahead) must not
// make the decoder stop at a full frame queue before it reaches that audio.
static void test_audio_master(const char *path) {
    char err[256];
    VDec *d = vdec_open(path, 48000, err, sizeof(err));
    CHECK(d != NULL);
    if (!d) return;
    unsigned char *rgba = malloc(320 * 240 * 4);
    AudioReader a = { .d = d };
    pthread_t th;
    pthread_create(&th, NULL, audio_thread, &a);

    const int steps = 75;   // 0.75 s of wall time = 3 s of media at 4x
    int frames = 0;
    double ac, pts;
    for (int step = 0; step < steps; step++) {
        if (vdec_audio_clock(d, &ac)) {
            while (vdec_take_frame(d, ac, false, rgba, &pts)) frames++;
        }
        usleep(10000);
    }
    atomic_store(&a.stop, true);
    pthread_join(th, NULL);
    long expected = steps * 1920L;
    CHECK(atomic_load(&a.frames_read) > expected * 0.8);   // audio kept flowing
    CHECK(frames > 3.0 * 25 * 0.6);                      // and video followed it
    if (atomic_load(&a.frames_read) <= expected * 0.8)
        printf("  audio starved: %ld of %ld samples\n", (long)atomic_load(&a.frames_read), expected);
    vdec_close(d);
    free(rgba);
}

// Reads `frames` of output audio as the device would, waiting for the decoder when it runs dry
static int read_out(VDec *d, float *buf, int frames) {
    int got = 0;
    for (int tries = 0; got < frames && tries < 2000; tries++) {
        int n = vdec_read_audio(d, buf + (size_t)got * 2, frames - got > 960 ? 960 : frames - got);
        got += n;
        if (n == 0) usleep(1000);
    }
    return got;
}

// Upward zero crossings of the left channel per second of output
static double tone_hz(const float *buf, int frames, int rate) {
    int ups = 0;
    for (int i = 1; i < frames; i++) if (buf[(i - 1) * 2] < 0 && buf[i * 2] >= 0) ups++;
    return ups * (double)rate / frames;
}

// Faster playback: media time advances `speed` times faster than the output, the 440 Hz tone of the
// test file stays at 440 Hz (resampling alone would raise it), and changing speed mid-play is seamless
static void test_speed(const char *path) {
    const double speeds[] = { 1.5, 2, 3 };
    const int rate = 48000, out = rate / 2;   // half a second of output per measurement
    float *buf = malloc(sizeof(float) * 2 * out);
    for (int k = 0; k < 3; k++) {
        char err[256];
        VDec *d = vdec_open(path, rate, err, sizeof(err));
        CHECK(d != NULL);
        if (!d) break;
        double sp = speeds[k], c0, c1;
        vdec_set_speed(d, sp);
        read_out(d, buf, rate / 10);   // let the filter fill up
        bool ok0 = vdec_audio_clock(d, &c0);
        int got = read_out(d, buf, out);
        bool ok1 = vdec_audio_clock(d, &c1);
        CHECK(ok0 && ok1 && got == out);
        double advanced = c1 - c0, want = (double)out / rate * sp, hz = tone_hz(buf, got, rate);
        CHECK(fabs(advanced - want) < want * 0.1);
        CHECK(fabs(hz - 440) < 440 * 0.05);
        if (fabs(advanced - want) >= want * 0.1 || fabs(hz - 440) >= 22)
            printf("  %.2fx: media advanced %.3f s (want %.3f), tone %.1f Hz\n", sp, advanced, want, hz);

        // back to normal speed while playing: still 440 Hz, media now at the output rate
        vdec_set_speed(d, 1);
        read_out(d, buf, rate / 10);
        vdec_audio_clock(d, &c0);
        got = read_out(d, buf, out / 2);
        vdec_audio_clock(d, &c1);
        CHECK(got == out / 2 && fabs((c1 - c0) - 0.25) < 0.04);
        CHECK(fabs(tone_hz(buf, got, rate) - 440) < 22);
        vdec_close(d);
    }
    free(buf);
}

static double rms(const float *buf, int from, int to) {
    double sum = 0;
    for (int i = from; i < to; i++) sum += buf[i * 2] * buf[i * 2];
    return sqrt(sum / (to - from));
}

// The voice filters, on a file whose sound is half a second of tone ("speech", quiet) in every second,
// over a hiss. The clock keeps following the media, also with a speed, and while they change.
static void test_voice(const char *path) {
    const int rate = 48000, n = 3 * rate;
    float *buf = malloc(sizeof(float) * 2 * n);
    double hiss[2], tone[2], c0, c1;
    static const int sets[] = { 0, VOICE_NOISE, VOICE_LEVEL, VOICE_CLARITY, VOICE_NOISE | VOICE_LEVEL | VOICE_CLARITY };
    for (int k = 0; k < 5; k++) {
        char err[256];
        VDec *d = vdec_open(path, rate, err, sizeof(err));
        CHECK(d != NULL);
        if (!d) break;
        vdec_set_voice(d, sets[k]);
        CHECK(read_out(d, buf, n) == n);
        for (int i = 0; i < n * 2; i++) if (!(fabsf(buf[i]) <= 1)) { CHECK(!"no clipping"); break; }
        double h = rms(buf, (int)(2.62 * rate), (int)(2.9 * rate)), t = rms(buf, (int)(2.12 * rate), (int)(2.4 * rate));
        if (k == 0) hiss[0] = h, tone[0] = t;
        hiss[1] = h, tone[1] = t;
        if (sets[k] == VOICE_NOISE) {
            CHECK(hiss[1] < hiss[0] * 0.5);
            CHECK(tone[1] > tone[0] * 0.7);
        }
        if (sets[k] == VOICE_LEVEL) CHECK(tone[1] > tone[0] * 2);
        // other filters and another speed while playing: the media still goes by at that speed
        vdec_set_voice(d, sets[(k + 1) % 5]);
        vdec_set_speed(d, k % 2 ? 2 : 1);
        read_out(d, buf, rate / 5);
        bool ok = vdec_audio_clock(d, &c0);
        int got = read_out(d, buf, rate);
        ok = ok && vdec_audio_clock(d, &c1);
        CHECK(ok && got == rate && fabs((c1 - c0) - (k % 2 ? 2 : 1)) < 0.12);
        if (!ok || fabs((c1 - c0) - (k % 2 ? 2 : 1)) >= 0.12) printf("  voice %d: advanced %.3f\n", sets[k], c1 - c0);
        vdec_seek(d, 1.0);
        CHECK(read_out(d, buf, rate / 2) == rate / 2);   // the filters start again after a seek
        CHECK(vdec_audio_clock(d, &c0) && fabs(c0 - 1.5 * 1 - (k % 2 ? 0.5 : 0)) < 0.15);
        vdec_close(d);
    }
    free(buf);
}

// Closing while the decoder thread is blocked on full buffers must not hang
static void test_close_while_blocked(const char *path) {
    char err[256];
    for (int i = 0; i < 5; i++) {
        VDec *d = vdec_open(path, 44100, err, sizeof(err));
        CHECK(d != NULL);
        if (!d) return;
        usleep(i * 30000);
        if (i % 2) vdec_seek(d, 1.0 + i * 0.3);
        vdec_close(d);
    }
}

static void test_errors(void) {
    char err[256] = "";
    VDec *d = vdec_open("/nonexistent/video.mp4", 48000, err, sizeof(err));
    CHECK(d == NULL);
    CHECK(err[0] != '\0');
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <test-video>...\n", argv[0]);
        return 2;
    }
    test_errors();
    if (argc > 2) test_voice(argv[--argc]);   // the last one
    for (int i = 1; i < argc; i++) {
        test_playback(argv[i]);
        test_audio_master(argv[i]);
        test_close_while_blocked(argv[i]);
    }
    test_speed(argv[1]);
    printf(failures ? "vdec: %d check(s) failed\n" : "vdec: all checks passed\n", failures);
    return failures != 0;
}
