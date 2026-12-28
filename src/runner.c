// runner.c - Runs electra as a child process and tracks per-video pipeline progress
#include "runner.h"
#include "raylib.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

/* ---------------------------------------------------------------- log */

static bool is_progress_line(const char *s) {
    return strncmp(s, "frame=", 6) == 0 || strncmp(s, "size=", 5) == 0;
}

static void log_push(Runner *r, const char *line) {
    // ffmpeg rewrites its progress line with \r: keep a single updating copy
    if (r->log_count > 0 && is_progress_line(line)) {
        int last = (r->log_start + r->log_count - 1) % RUN_LOG_MAX;
        if (is_progress_line(r->lines[last])) {
            free(r->lines[last]);
            r->lines[last] = strdup(line);
            return;
        }
    }
    if (r->log_count == RUN_LOG_MAX) {
        free(r->lines[r->log_start]);
        r->log_start = (r->log_start + 1) % RUN_LOG_MAX;
        r->log_count--;
    }
    r->lines[(r->log_start + r->log_count) % RUN_LOG_MAX] = strdup(line);
    r->log_count++;
}

int runner_line_count(const Runner *r) { return r->log_count; }

const char *runner_line(const Runner *r, int i) {
    return r->lines[(r->log_start + i) % RUN_LOG_MAX];
}

int runner_count(const Runner *r, int status) {
    int n = 0;
    for (int i = 0; i < r->nvideos; i++) n += r->videos[i].status == status;
    return n;
}

void runner_free(Runner *r) {
    for (int i = 0; i < r->log_count; i++) free(r->lines[(r->log_start + i) % RUN_LOG_MAX]);
    r->log_start = r->log_count = 0;
}

/* ---------------------------------------------------------------- parsing */

static RunVideo *find_by_base(Runner *r, const char *base, size_t len) {
    for (int i = 0; i < r->nvideos; i++) {
        if (strlen(r->videos[i].base) == len && strncmp(r->videos[i].base, base, len) == 0) return &r->videos[i];
    }
    return NULL;
}

static RunVideo *find_by_path(Runner *r, const char *line) {
    for (int i = 0; i < r->nvideos; i++) {
        if (strstr(line, r->videos[i].video) || strstr(line, r->videos[i].base)) return &r->videos[i];
    }
    return NULL;
}

static void set_label(RunVideo *v, const char *s) {
    snprintf(v->label, sizeof(v->label), "%s", s);
    size_t n = strlen(v->label);
    while (n > 0 && (v->label[n - 1] == '.' || v->label[n - 1] == ' ')) v->label[--n] = '\0';
}

static void parse_line(Runner *r, const char *line) {
    if (strncmp(line, "Error: ", 7) == 0 && strstr(line, "failed for '")) {
        RunVideo *v = find_by_path(r, line);
        if (v && v->status != RV_FAILED) {   // else it said why already
            v->status = RV_FAILED;
            set_label(v, line + 7);
        }
        return;
    }
    if (line[0] != '[') return;
    const char *end = strstr(line, "] ");
    if (!end) return;
    RunVideo *v = find_by_base(r, line + 1, (size_t)(end - line - 1));
    if (!v) return;
    const char *msg = end + 2;
    if (v->status == RV_PENDING) v->status = RV_RUNNING;

    const char *st = strstr(msg, ">>> [");
    if (st && st[5] >= '1' && st[5] <= '0' + RUN_STAGES && st[6] == '/') {
        v->stage = st[5] - '0';
        const char *lbl = strchr(st + 5, ']');
        if (lbl) set_label(v, lbl[1] == ' ' ? lbl + 2 : lbl + 1);
    } else if (strncmp(msg, ">>> ", 4) == 0) {
        set_label(v, msg + 4);
    } else if (strncmp(msg, "Done:", 5) == 0 || strncmp(msg, "Successfully compiled:", 22) == 0) {
        v->status = RV_DONE;
        v->stage = RUN_STAGES;
        set_label(v, "PDF ready");
    } else if (strncmp(msg, "Error", 5) == 0) {
        v->status = RV_FAILED;
        v->no_speech = strstr(msg, "no speech found") != NULL;
        set_label(v, v->no_speech ? "No speech found in the audio" : msg);
    } else if (strstr(msg, "repair") || strstr(msg, "Compiling") || strstr(msg, "Resolving")) {
        set_label(v, msg);
    }
}

static void finish_line(Runner *r) {
    r->partial[r->partial_len] = '\0';
    if (r->partial_len > 0) {
        log_push(r, r->partial);
        parse_line(r, r->partial);
    }
    r->partial_len = 0;
}

void runner_add_document(Runner *r, const char *name) {
    RunVideo *v = &r->videos[r->nvideos++];
    snprintf(v->base, sizeof(v->base), "%s", name);
    snprintf(v->video, sizeof(v->video), "%s/%s.pdf", r->out_dir, name);
    v->document = true;
    set_label(v, "One document of these lectures");
}

/* ---------------------------------------------------------------- process */

#ifdef _WIN32

bool runner_start(Runner *r, const char *electra, const char *const *args, int nargs,
                  const char *const *videos, int nvideos, const char *out_dir, char *err, int errlen) {
    (void)r; (void)electra; (void)args; (void)nargs; (void)videos; (void)nvideos; (void)out_dir;
    snprintf(err, errlen, "Running electra is not supported on Windows yet (use WSL)");
    return false;
}
void runner_poll(Runner *r) { (void)r; }
void runner_cancel(Runner *r) { (void)r; }

#else

bool runner_start(Runner *r, const char *electra, const char *const *args, int nargs,
                  const char *const *videos, int nvideos, const char *out_dir, char *err, int errlen) {
    if (r->running) {
        snprintf(err, errlen, "a transcription is already running");
        return false;
    }
    runner_free(r);
    memset(r, 0, sizeof(*r));
    snprintf(r->out_dir, sizeof(r->out_dir), "%s", out_dir);
    for (int i = 0; i < nvideos && i < RUN_MAX_VIDEOS; i++) {
        RunVideo *v = &r->videos[r->nvideos++];
        snprintf(v->video, sizeof(v->video), "%s", videos[i]);
        const char *name = strrchr(videos[i], '/');
        snprintf(v->base, sizeof(v->base), "%s", name ? name + 1 : videos[i]);
        char *dot = strrchr(v->base, '.');
        if (dot && dot != v->base) *dot = '\0';
        set_label(v, "Waiting");
        size_t len = strlen(videos[i]);
        if (len > 4 && !strcmp(videos[i] + len - 4, ".tex")) {   // a lecture that has its notes, for a document
            v->status = RV_DONE;
            v->stage = RUN_STAGES;
            set_label(v, "Notes ready");
        }
    }

    // the user's login shell, so electra finds what their profile puts on PATH (an app started from
    // Finder may have no SHELL)
    const char *shell = getenv("SHELL");
    struct passwd *pw = (!shell || !shell[0]) ? getpwuid(getuid()) : NULL;
    if (pw && pw->pw_shell && pw->pw_shell[0]) shell = pw->pw_shell;
    if (!shell || !shell[0]) shell = "/bin/bash";
    const char **argv = calloc((size_t)nargs + 5, sizeof(char *));
    int k = 0;
    argv[k++] = shell;
    argv[k++] = "-lc";
    argv[k++] = "exec \"$0\" \"$@\"";
    argv[k++] = electra;
    for (int i = 0; i < nargs; i++) argv[k++] = args[i];
    argv[k] = NULL;

    int fds[2];
    if (pipe(fds) != 0) {
        snprintf(err, errlen, "pipe failed: %s", strerror(errno));
        free(argv);
        return false;
    }
    pid_t pid = fork();
    if (pid < 0) {
        snprintf(err, errlen, "fork failed: %s", strerror(errno));
        close(fds[0]);
        close(fds[1]);
        free(argv);
        return false;
    }
    if (pid == 0) {
        setpgid(0, 0);   // own process group, so cancel can stop every child (whisper, claude, ...)
        dup2(fds[1], STDOUT_FILENO);
        dup2(fds[1], STDERR_FILENO);
        close(fds[0]);
        close(fds[1]);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) dup2(devnull, STDIN_FILENO);
        setenv("PYTHONUNBUFFERED", "1", 1);
        if (out_dir[0] && chdir(out_dir) != 0) { /* electra creates it; stay in the current directory */ }
        execv(shell, (char *const *)argv);
        fprintf(stderr, "Error: cannot execute %s: %s\n", shell, strerror(errno));
        _exit(127);
    }
    setpgid(pid, pid);
    free(argv);
    close(fds[1]);
    fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);

    r->pid = pid;
    r->fd = fds[0];
    r->running = r->started = true;
    r->t_start = GetTime();
    return true;
}

void runner_poll(Runner *r) {
    if (!r->running) return;
    char buf[8192];
    for (;;) {
        ssize_t n = read(r->fd, buf, sizeof(buf));
        if (n > 0) {
            for (ssize_t i = 0; i < n; i++) {
                char c = buf[i];
                if (c == '\n' || c == '\r') finish_line(r);
                else if (r->partial_len < (int)sizeof(r->partial) - 1) r->partial[r->partial_len++] = c;
            }
            continue;
        }
        if (n == 0) {   // EOF: every writer has exited
            close(r->fd);
            r->fd = -1;
        }
        break;
    }

    if (r->cancelled && GetTime() - r->t_cancel > 4.0) kill(-r->pid, SIGKILL);

    int status;
    pid_t w = waitpid(r->pid, &status, WNOHANG);
    if (w != r->pid) return;

    if (r->fd >= 0) {   // drain anything left behind by the shell
        ssize_t n;
        while ((n = read(r->fd, buf, sizeof(buf))) > 0) {
            for (ssize_t i = 0; i < n; i++) {
                if (buf[i] == '\n' || buf[i] == '\r') finish_line(r);
                else if (r->partial_len < (int)sizeof(r->partial) - 1) r->partial[r->partial_len++] = buf[i];
            }
        }
        close(r->fd);
        r->fd = -1;
    }
    finish_line(r);

    r->running = false;
    r->t_end = GetTime();
    r->exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    for (int i = 0; i < r->nvideos; i++) {
        RunVideo *v = &r->videos[i];
        if (v->status == RV_DONE || v->status == RV_FAILED) continue;
        if (r->exit_code == 0 && !r->cancelled) {
            v->status = RV_DONE;
            v->stage = RUN_STAGES;
            if (strcmp(v->label, "Waiting") == 0 || v->label[0] == '\0') set_label(v, "Finished");
        } else {
            v->status = RV_FAILED;
            set_label(v, r->cancelled ? "Cancelled" : "Stopped");
        }
    }
    char msg[128];
    snprintf(msg, sizeof(msg), r->cancelled ? "--- cancelled (exit %d) ---" : "--- electra exited with code %d ---",
             r->exit_code);
    log_push(r, msg);
}

void runner_cancel(Runner *r) {
    if (!r->running || r->cancelled) return;
    r->cancelled = true;
    r->t_cancel = GetTime();
    kill(-r->pid, SIGTERM);
}

#endif
