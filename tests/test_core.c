// test_core.c - Headless checks for link parsing and electra progress tracking
#include "../src/links.h"
#include "../src/runner.h"
#include "../src/script.h"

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

    parse_link("file:///s/deck.pdf#nameddest=page%3D4", "/n/notes.pdf", &t);
    CHECK(t.kind == LK_PDF && !strcmp(t.path, "/s/deck.pdf") && t.page == 3);

    CHECK(parse_time("90") == 90 && parse_time("01:30") == 90);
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

int main(int argc, char **argv) {
    test_links();
    test_script();
    if (argc > 1) test_runner(argv[1]);
    printf(failures ? "%d check(s) failed\n" : "all checks passed\n", failures);
    return failures != 0;
}
