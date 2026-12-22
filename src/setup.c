// setup.c - The bundled electra and its one-time download (see setup.h)
#include "setup.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __APPLE__
#include <limits.h>
#include <mach-o/dyld.h>
#endif

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
// ---- protected by lock
static int state = SETUP_NONE, missing_mb, percent;
static char message[512];

const char *setup_bundled(void) {
    static char path[2048];
    static bool looked;
    if (looked) return path;
    looked = true;
    const char *env = getenv("ELECTRA_BUNDLED");
    if (env && env[0]) snprintf(path, sizeof(path), "%s", env);
#ifdef __APPLE__
    else {   // <app>/Contents/MacOS/electra-gui -> <app>/Contents/Resources/backend/eLecTra.sh
        char exe[2048], real[PATH_MAX];
        uint32_t size = sizeof(exe);
        if (_NSGetExecutablePath(exe, &size) == 0 && realpath(exe, real)) {
            char *slash = strrchr(real, '/');
            if (slash) *slash = '\0';
            snprintf(path, sizeof(path), "%s/../Resources/backend/eLecTra.sh", real);
        }
    }
#endif
    if (access(path, X_OK) != 0) path[0] = '\0';
    return path;
}

const char *setup_electra(const char *command) {
    return !strcmp(command, "electra") && setup_bundled()[0] ? setup_bundled() : command;
}

// Runs the bundled electra with one option; its output, line by line, goes to `each`
static int run(const char *option, void (*each)(const char *line)) {
    char cmd[4400] = "'";
    int n = 1;
    for (const char *p = setup_bundled(); *p && n < (int)sizeof(cmd) - 64; p++) {   // quoted for the shell
        if (*p == '\'') n += snprintf(cmd + n, sizeof(cmd) - n, "'\\''");
        else cmd[n++] = *p;
    }
    snprintf(cmd + n, sizeof(cmd) - n, "' %s 2>&1", option);
    FILE *f = popen(cmd, "r");
    if (!f) return -1;
    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        each(line);
    }
    return pclose(f);
}

static void on_check(const char *line) {
    int mb;
    pthread_mutex_lock(&lock);
    if (sscanf(line, "missing %*s %d", &mb) == 1) missing_mb += mb;
    pthread_mutex_unlock(&lock);
}

static void on_setup(const char *line) {
    int p, at = 0;
    pthread_mutex_lock(&lock);
    if (sscanf(line, "PROGRESS %d %n", &p, &at) == 1 && at > 0) {
        percent = p;
        snprintf(message, sizeof(message), "%s", line + at);
    } else if (!strncmp(line, "Error: ", 7)) {
        snprintf(message, sizeof(message), "%s", line + 7);
    }
    pthread_mutex_unlock(&lock);
}

static void *check_main(void *arg) {
    int r = run("--check", on_check);
    pthread_mutex_lock(&lock);
    state = r == 0 ? SETUP_READY : missing_mb > 0 ? SETUP_NEEDED : SETUP_NONE;   // it cannot tell: don't get in the way
    pthread_mutex_unlock(&lock);
    return arg;
}

static void *setup_main(void *arg) {
    int r = run("--setup", on_setup);
    pthread_mutex_lock(&lock);
    state = r == 0 ? SETUP_READY : SETUP_FAILED;
    pthread_mutex_unlock(&lock);
    return arg;
}

static void start(void *(*fn)(void *)) {
    pthread_t th;
    if (pthread_create(&th, NULL, fn, NULL) == 0) pthread_detach(th);
}

int setup_state(void) {
    static bool asked;
    if (!asked) {
        asked = true;
        if (setup_bundled()[0]) {
            state = SETUP_CHECKING;
            start(check_main);
        }
    }
    pthread_mutex_lock(&lock);
    int s = state;
    pthread_mutex_unlock(&lock);
    return s;
}

int setup_missing_mb(void) {
    pthread_mutex_lock(&lock);
    int mb = missing_mb;
    pthread_mutex_unlock(&lock);
    return mb;
}

void setup_start(void) {
    pthread_mutex_lock(&lock);
    bool go = state == SETUP_NEEDED || state == SETUP_FAILED;
    if (go) {
        state = SETUP_RUNNING;
        percent = 0;
        snprintf(message, sizeof(message), "Starting");
    }
    pthread_mutex_unlock(&lock);
    if (go) start(setup_main);
}

double setup_progress(void) {
    pthread_mutex_lock(&lock);
    double p = percent / 100.0;
    pthread_mutex_unlock(&lock);
    return p < 0 ? 0 : p > 1 ? 1 : p;
}

void setup_message(char *out, int outlen) {
    pthread_mutex_lock(&lock);
    snprintf(out, outlen, "%s", message);
    pthread_mutex_unlock(&lock);
}
