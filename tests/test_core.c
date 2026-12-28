// test_core.c - Headless checks for link parsing and electra progress tracking
#include "../src/config.h"
#include "../src/links.h"
#include "../src/runner.h"
#include "../src/script.h"
#include "../src/resample.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

// runner.c only needs raylib's clock
double GetTime(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec + tv.tv_usec / 1e6;
}

static int failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static void test_links(void) {
    LinkTarget t;
    const char *doc = "/Users/x/uni/anndl/transcription/lecture.pdf";

    parse_link("file:///Users/x/uni/anndl/lessons/01 - DeepLearningIntro.pdf#page=36", doc, &t);
    CHECK(t.kind == LK_PDF && t.page == 35 && !strcmp(t.path, "/Users/x/uni/anndl/lessons/01 - DeepLearningIntro.pdf"));

    parse_link("file:///Users/x/uni/anndl/transcription/player.html?v=file:///Users/x/uni/anndl/videos/"
               "Matteo Matteucci's Personal Room-20260917 1415-1.mp4&t=03:21", doc, &t);
    CHECK(t.kind == LK_VIDEO && t.seconds == 201);
    CHECK(!strcmp(t.path, "/Users/x/uni/anndl/videos/Matteo Matteucci's Personal Room-20260917 1415-1.mp4"));

    parse_link("file:///v/lec%2001.mp4#t=1:02:03", doc, &t);
    CHECK(t.kind == LK_VIDEO && t.seconds == 3723 && !strcmp(t.path, "/v/lec 01.mp4"));

    parse_link("../slides/deck.pdf#page=2", doc, &t);
    CHECK(t.kind == LK_PDF && t.page == 1 && !strcmp(t.path, "/Users/x/uni/anndl/transcription/../slides/deck.pdf"));

    parse_link("https://example.com/a?b=c", doc, &t);
    CHECK(t.kind == LK_WEB && !strcmp(t.path, "https://example.com/a?b=c"));

    parse_link("file:///s/deck.pdf#nameddest=page%3D4", "/n/notes.pdf", &t);
    CHECK(t.kind == LK_PDF && !strcmp(t.path, "/s/deck.pdf") && t.page == 3);

    CHECK(parse_time("90") == 90 && parse_time("01:30") == 90);

    // a recording on Webex (notes of a streamed recording), at a time
    parse_link("https://politecnicomilano.webex.com/recordingservice/sites/politecnicomilano/recording/0123abcd/playback#t=12:34", doc, &t);
    CHECK(t.kind == LK_VIDEO && t.seconds == 754 &&
          !strcmp(t.path, "https://politecnicomilano.webex.com/recordingservice/sites/politecnicomilano/recording/0123abcd/playback"));
    // a course document on WeBeep (documents on demand), at a page; its address stays encoded
    parse_link("https://webeep.polimi.it/pluginfile.php/9/mod_folder/content/0/01%20-%20Intro.pdf#page=12", doc, &t);
    CHECK(t.kind == LK_PDF && t.page == 11 && !strcmp(t.path, "https://webeep.polimi.it/pluginfile.php/9/mod_folder/content/0/01%20-%20Intro.pdf"));
    parse_link("https://webex.com.evil.example/recording/x.pdf", doc, &t);   // not Webex
    CHECK(t.kind == LK_PDF);
}

static void test_config(void) {
    char path[256];
    snprintf(path, sizeof(path), "/tmp/electra-test-config-%d", (int)getpid());
    FILE *f = fopen(path, "w");
    fputs("# made by llm_config.py\nLLM_CLI=gemini\nLLM_COMMAND=gemini -p\nLLM_PROMPT_MODE=arg\nOTHER=kept\n", f);
    fclose(f);
    Config c;
    CHECK(config_load(&c, path));
    CHECK(!strcmp(c.llm_cli, "gemini") && !strcmp(c.llm_mode, "arg") && c.stream_recordings && !c.stream_documents);
    config_use_preset(&c, "claude");
    c.stream_recordings = false;
    c.stream_documents = true;
    char err[256];
    CHECK(config_save(&c, path, err, sizeof(err)));
    Config d;
    CHECK(config_load(&d, path));
    CHECK(!strcmp(d.llm_cli, "claude") && !strcmp(d.llm_command, "claude -p --tools \"\"") && !strcmp(d.llm_mode, "stdin"));
    CHECK(!d.stream_recordings && d.stream_documents);
    f = fopen(path, "r");
    char text[1024] = "";
    size_t n = fread(text, 1, sizeof(text) - 1, f);
    text[n] = '\0';
    fclose(f);
    CHECK(strstr(text, "# made by llm_config.py\n") && strstr(text, "OTHER=kept\n"));   // the rest is left alone
    CHECK(strstr(text, "LLM_CLI=claude\n") && !strstr(text, "gemini"));
    CHECK(!strstr(text, "LLM_MODEL") && !strstr(text, "LLM_EFFORT"));   // not chosen: not written
    snprintf(d.llm_model, sizeof(d.llm_model), "sonnet");
    snprintf(d.llm_effort, sizeof(d.llm_effort), "low");
    config_use_preset(&d, "claude");   // the same tool: kept
    CHECK(config_save(&d, path, err, sizeof(err)) && config_load(&c, path));
    CHECK(!strcmp(c.llm_model, "sonnet") && !strcmp(c.llm_effort, "low"));
    config_use_preset(&c, "agy");      // another one: its own
    CHECK(config_save(&c, path, err, sizeof(err)) && config_load(&d, path));
    CHECK(!strcmp(d.llm_cli, "agy") && !d.llm_model[0] && !d.llm_effort[0]);
    remove(path);
    CHECK(!config_load(&d, path) && d.stream_recordings && !d.stream_documents && !d.llm_cli[0]);   // defaults
}

static void test_script(void) {
    char *argv[16], store[512];
    int n = script_split("click \"Open slide\" 'a b' plain # comment", argv, 16, store, sizeof(store));
    CHECK(n == 4 && !strcmp(argv[0], "click") && !strcmp(argv[1], "Open slide") && !strcmp(argv[2], "a b") &&
          !strcmp(argv[3], "plain"));
    n = script_split("type \"say \\\"hi\\\"\\n\"", argv, 16, store, sizeof(store));
    CHECK(n == 2 && !strcmp(argv[1], "say \"hi\"\n"));
    CHECK(script_split("echo \"unterminated", argv, 16, store, sizeof(store)) == -1);
    CHECK(script_split("   # only a comment", argv, 16, store, sizeof(store)) == 0);
    n = script_split("a\"b c\"d", argv, 16, store, sizeof(store));   // quotes inside a word
    CHECK(n == 1 && !strcmp(argv[0], "ab cd"));
    // a tiny store must truncate safely, never overflow
    char tiny[8];
    n = script_split("abcdefghijkl mnop", argv, 16, tiny, sizeof(tiny));
    CHECK(n >= 1 && strlen(argv[0]) < sizeof(tiny));

    SB sb;
    sb_init(&sb);
    sb_json_str(&sb, "quote\" back\\ nl\n tab\t \x01");
    CHECK(!strcmp(sb.buf, "\"quote\\\" back\\\\ nl\\n tab\\t \\u0001\""));
    sb_clear(&sb);
    sb_json_num(&sb, 3);
    sb_puts(&sb, " ");
    sb_json_num(&sb, 2.5);
    sb_puts(&sb, " ");
    sb_json_num(&sb, 0.0 / 0.0);
    CHECK(!strcmp(sb.buf, "3 2.5000 null"));
    sb_clear(&sb);
    for (int i = 0; i < 1000; i++) sb_printf(&sb, "%d,", i);   // growth
    CHECK(sb.len > 3000 && !strncmp(sb.buf, "0,1,2,", 6));
    sb_free(&sb);

    bool valid;
    CHECK(script_compare("10", ">", "9", &valid) && valid);         // numeric, not lexicographic
    CHECK(script_compare("2.95", ">=", "2.9", &valid));
    CHECK(!script_compare("abc", "==", "abd", &valid));
    CHECK(script_compare("Open slide 2 of x.pdf", "~", "slide 2", &valid));
    CHECK(script_compare("pdf", "!=", "video", &valid));
    CHECK(script_compare("Ready", "!~", "Cannot", &valid) && valid);
    CHECK(!script_compare("Cannot play", "!~", "Cannot", &valid));
    script_compare("1", "=~", "1", &valid);
    CHECK(!valid);
}

static void test_runner(const char *fake) {
    Runner r = { 0 };
    const char *videos[] = { "/v/Lecture A.mp4", "/v/Lecture B.mp4" };
    const char *args[] = { "-o", "/tmp", "-c", "Course", "--", videos[0], videos[1] };
    char err[256];
    CHECK(runner_start(&r, fake, args, 7, videos, 2, "/tmp", err, sizeof(err)));
    double t0 = GetTime();
    while (r.running && GetTime() - t0 < 20) {
        runner_poll(&r);
        usleep(20000);
    }
    CHECK(!r.running && r.exit_code == 0);
    CHECK(r.videos[0].status == RV_DONE && r.videos[0].stage == RUN_STAGES);
    CHECK(r.videos[1].status == RV_FAILED);
    CHECK(strstr(r.videos[1].label, "Compilation failed") != NULL);
    // the ffmpeg \r progress lines collapse into one entry
    int progress = 0;
    for (int i = 0; i < runner_line_count(&r); i++) progress += strncmp(runner_line(&r, i), "size=", 5) == 0;
    CHECK(progress == 1);
    // the shell received every argument intact
    int saw_args = 0;
    for (int i = 0; i < runner_line_count(&r); i++) saw_args |= strstr(runner_line(&r, i), "ARGS: -o /tmp -c Course -- /v/Lecture A.mp4 /v/Lecture B.mp4") != NULL;
    CHECK(saw_args);
    runner_free(&r);

    // cancellation stops the whole process group
    Runner c = { 0 };
    const char *slow[] = { "--slow" };
    CHECK(runner_start(&c, fake, slow, 1, videos, 1, "/tmp", err, sizeof(err)));
    usleep(300000);
    runner_poll(&c);
    runner_cancel(&c);
    t0 = GetTime();
    while (c.running && GetTime() - t0 < 10) {
        runner_poll(&c);
        usleep(20000);
    }
    CHECK(!c.running && c.cancelled && c.videos[0].status == RV_FAILED);
    runner_free(&c);
}

// A trackpad flick: finger events at ~90 Hz with jittery spacing, then momentum events at 60 Hz
// with decaying speed, each delivered 2 ms after it happened. Frames run at 120 Hz and take what
// has arrived. Summing per frame judders; the resampler must move evenly and lose nothing.
// Frames shown every 8.33 ms but started 5 and 12 ms apart (the macOS OpenGL swap): the frame clock
// must step evenly; late frames skip whole refreshes; an idle wait starts over at the real time.
static void test_frame_clock(void) {
    const double P = 1.0 / 120;
    FrameClock c = { 0 };
    double now = 100, prev = fc_tick(&c, now, P), worst = 0;
    for (int i = 1; i < 240; i++) {
        now += (i % 2) ? 0.005 : 2 * P - 0.005;
        double t = fc_tick(&c, now, P);
        if (i > 20) worst = fmax(worst, fabs((t - prev) - P));
        CHECK(fabs(t - now) < P);   // never far from the real time
        prev = t;
    }
    CHECK(worst < 0.0008);   // even steps (the starts are 3.3 ms off)
    // a 60 Hz display (or every other refresh missed) with a 120 Hz period: steps of two refreshes
    for (int i = 0; i < 60; i++) {
        now += 2 * P;
        double t = fc_tick(&c, now, P);
        if (i > 10) CHECK(fabs((t - prev) - 2 * P) < 0.0005);
        prev = t;
    }
    // an idle wait: the clock restarts at the real time
    now += 0.5;
    CHECK(fc_tick(&c, now, P) == now);
}

// A 60 Hz display, where macOS lets two frames start per refresh (3 and 14 ms apart), after idle frames
// one refresh apart. The clock must neither run ahead nor step back: with the list at its top and a
// flick pushing it further up, each step back would show it away from the top for a moment.
static void test_fast_frames(void) {
    const double P = 1.0 / 60;
    static const double gaps[][2] = { { 0.003, 2.0 / 120 }, { 0.008, 2.0 / 120 }, { 0.0025, 0.0055 } };   // first, both
    for (int g = 0; g < 3; g++) {
        FrameClock c = { 0 };
        Resampler r = { 0 };
        double now = 100, prev = 0, start = 0, ev = 0, scroll = 0, away = 0, worst = 0;
        unsigned seed = 3;
        for (int i = 0; i < 260; i++) {
            if (i < 20) now += P;
            else now = now + (i % 2 ? gaps[g][1] - gaps[g][0] : gaps[g][0]) + ((int)(rand_r(&seed) % 5) - 2) * 0.0003;
            if (i == 20) start = ev = now;
            for (; i >= 20 && ev + 0.002 < now; ev += P) rs_add(&r, ev, 0, 1500 * exp(-(ev - start) / 0.35) * P);
            double t = fc_tick(&c, now, P), dx, dy;
            CHECK(t >= prev);
            CHECK(fabs(t - now) <= P * 1.01);
            if (i > 60) worst = fmax(worst, fabs(t - prev - gaps[g][1] / 2));
            prev = t;
            rs_take(&r, t, &dx, &dy);
            scroll = fmax(0, scroll - dy);
            away = fmax(away, scroll);
        }
        CHECK(away < 0.01);
        CHECK(worst < 0.002);   // even steps
    }
}

static void test_resample(void) {
    enum { MAXE = 512, MAXF = 1024 };
    static double et[MAXE], ed[MAXE], out[MAXF], naive[MAXF], ft[MAXF];
    int ne = 0, nf = 0;
    double t = 1.0, total = 0, v = 1500;
    unsigned seed = 7;
    while (t < 1.4) {
        double dt = 1 / 90.0 + ((int)(rand_r(&seed) % 5) - 2) * 0.0008;
        t += dt;
        et[ne] = t;
        ed[ne] = v * dt;
        total += ed[ne++];
    }
    double t0 = t;
    while (v > 20 && ne < MAXE) {
        t += 1 / 60.0;
        double v1 = 1500 * exp(-(t - t0) / 0.35);
        et[ne] = t;
        ed[ne] = (v + v1) / 2 / 60;
        total += ed[ne++];
        v = v1;
    }
    Resampler r = { 0 };
    int k = 0;
    for (double f = 1.0; f < t + 0.2 && nf < MAXF; f += 1 / 120.0, nf++) {
        naive[nf] = 0;
        while (k < ne && et[k] + 0.002 <= f) {
            rs_add(&r, et[k], 0, ed[k]);
            naive[nf] += ed[k++];
        }
        double dx;
        rs_take(&r, f, &dx, &out[nf]);
        ft[nf] = f;
    }
    double sum = 0;
    for (int i = 0; i < nf; i++) sum += out[i];
    CHECK(fabs(sum - total) < 0.01);   // nothing lost
    CHECK(!rs_pending(&r));

    // finger phase at constant speed: 1500 pt/s = 12.5 pt per frame
    double dev_rs = 0, dev_naive = 0;
    for (int i = 0; i < nf; i++) {
        if (ft[i] < 1.1 || ft[i] > 1.38) continue;
        dev_rs = fmax(dev_rs, fabs(out[i] - 12.5) / 12.5);
        dev_naive = fmax(dev_naive, fabs(naive[i] - 12.5) / 12.5);
    }
    CHECK(dev_naive > 0.5);   // the problem is real...
    CHECK(dev_rs < 0.05);     // ...and gone
    // momentum: every frame moves, a little less than the one before
    int stalls = 0, jumps = 0, naive_stalls = 0;
    for (int i = 1; i < nf; i++) {
        if (ft[i] < t0 + 0.05 || 1500 * exp(-(ft[i] - t0) / 0.35) < 100) continue;
        if (out[i] <= 0) stalls++;
        if (naive[i] <= 0) naive_stalls++;
        if (out[i] > out[i - 1] * 1.02 || out[i] < out[i - 1] * 0.85) jumps++;
    }
    CHECK(naive_stalls > 10);
    CHECK(stalls == 0 && jumps == 0);
    if (stalls || jumps || dev_rs >= 0.05) printf("resample: dev %.3f (naive %.3f), %d stalls, %d jumps\n", dev_rs, dev_naive, stalls, jumps);

    // a second flick much later starts from rest, without replaying old motion
    rs_add(&r, t + 5, 0, 10);
    double dx, dy, got = 0;
    for (int i = 0; i < 10; i++) {
        rs_take(&r, t + 5 + 0.002 + i / 120.0, &dx, &dy);
        CHECK(dy >= 0 && dy <= 10);
        got += dy;
    }
    CHECK(fabs(got - 10) < 1e-6);
}

// Why a video failed: the first reason stays, and audio without speech is told apart
static void test_no_speech(const char *script) {
    static Runner r;
    char err[256];
    const char *args[] = { "--no-speech" }, *videos[] = { "/v/Quiet Room.mp4", "/v/Lecture B.mp4" };
    CHECK(runner_start(&r, script, args, 1, videos, 2, "", err, sizeof(err)));
    for (int i = 0; i < 1000 && r.running; i++) {
        runner_poll(&r);
        usleep(10000);
    }
    CHECK(!r.running && r.exit_code == 1);
    CHECK(r.videos[0].status == RV_FAILED && r.videos[0].no_speech);
    CHECK(!strcmp(r.videos[0].label, "No speech found in the audio"));
    CHECK(r.videos[1].status == RV_FAILED && !r.videos[1].no_speech);
    CHECK(strstr(r.videos[1].label, "Whisper stopped") != NULL);
    runner_free(&r);
}

int main(int argc, char **argv) {
    test_links();
    test_config();
    test_script();
    test_fast_frames();
    test_resample();
    test_frame_clock();
    if (argc > 1) test_runner(argv[1]);
    if (argc > 1) test_no_speech(argv[1]);
    printf(failures ? "%d check(s) failed\n" : "all checks passed\n", failures);
    return failures != 0;
}
