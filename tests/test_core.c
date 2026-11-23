// test_core.c - Headless checks for link parsing and electra progress tracking
#include "../src/links.h"
#include "../src/runner.h"

#include <stdio.h>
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

    CHECK(parse_time("90") == 90 && parse_time("01:30") == 90);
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

int main(int argc, char **argv) {
    test_links();
    if (argc > 1) test_runner(argv[1]);
    printf(failures ? "%d check(s) failed\n" : "all checks passed\n", failures);
    return failures != 0;
}
