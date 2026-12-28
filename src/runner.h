// runner.h - Runs electra as a child process and tracks per-video pipeline progress
#ifndef ELECTRA_RUNNER_H
#define ELECTRA_RUNNER_H

#include <stdbool.h>

#define RUN_MAX_VIDEOS 64
#define RUN_LOG_MAX 4000
#define RUN_STAGES 5

enum { RV_PENDING, RV_RUNNING, RV_DONE, RV_FAILED };

typedef struct {
    char base[512];          // video file name without extension (electra's log prefix)
    char video[2048];
    int stage;               // last pipeline stage reported, 0..RUN_STAGES
    int status;
    char label[256];         // latest human-readable step description
    bool no_speech;          // failed because its audio holds no speech
    bool document;           // not a lecture: the document made of them all
} RunVideo;

typedef struct {
    int pid, fd;
    bool running, started, cancelled;
    int exit_code;
    double t_start, t_end, t_cancel;
    RunVideo videos[RUN_MAX_VIDEOS + 1];   // and the document
    int nvideos;
    char out_dir[2048];
    char *lines[RUN_LOG_MAX];
    int log_start, log_count;
    char partial[4096];
    int partial_len;
} Runner;

// Starts `<shell> -lc 'exec "$0" "$@"' <electra> <args...>` so the user's login PATH is available.
bool runner_start(Runner *r, const char *electra, const char *const *args, int nargs,
                  const char *const *videos, int nvideos, const char *out_dir, char *err, int errlen);
// After runner_start: one more thing the job reports about, the document `name`
void runner_add_document(Runner *r, const char *name);
void runner_poll(Runner *r);
void runner_cancel(Runner *r);
void runner_free(Runner *r);

int runner_line_count(const Runner *r);
const char *runner_line(const Runner *r, int i);
int runner_count(const Runner *r, int status);

#endif
