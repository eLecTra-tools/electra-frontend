// update.c - Finding, downloading and starting a new version (see update.h)
#include "update.h"
#include "setup.h"

#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
// ---- protected by lock
static int state = UPDATE_NONE, percent;
static char message[512], current[32], latest[32], page[512];
static bool downloaded;   // an earlier run downloaded it already

static const char *installer(void) {   // $ELECTRA_INSTALLER: another one, for tests
    static char path[PATH_MAX + 64];
    static bool looked;
    if (looked) return path;
    looked = true;
    const char *env = getenv("ELECTRA_INSTALLER");
    if (env && env[0]) snprintf(path, sizeof(path), "%s", env);
#ifdef __APPLE__
    else {   // <app>/Contents/MacOS/electra-gui -> <app>/Contents/Resources/install.sh
        char exe[2048], real[PATH_MAX];
        uint32_t size = sizeof(exe);
        if (_NSGetExecutablePath(exe, &size) == 0 && realpath(exe, real)) {
            char *slash = strrchr(real, '/');
            if (slash) *slash = '\0';
            snprintf(path, sizeof(path), "%s/../Resources/install.sh", real);
        }
    }
#endif
    if (access(path, X_OK) != 0) path[0] = '\0';
    return path;
}

static void on_line(const char *line) {
    int p, at = 0;
    pthread_mutex_lock(&lock);
    if (!strncmp(line, "current ", 8)) snprintf(current, sizeof(current), "%s", line + 8);
    else if (!strncmp(line, "latest ", 7)) snprintf(latest, sizeof(latest), "%s", line + 7);
    else if (!strncmp(line, "page ", 5)) snprintf(page, sizeof(page), "%s", line + 5);
    else if (!strcmp(line, "downloaded")) downloaded = true;
    else if (sscanf(line, "PROGRESS %d %n", &p, &at) == 1 && at > 0) {
        percent = p;
        snprintf(message, sizeof(message), "%s", line + at);
    } else if (!strncmp(line, "Error: ", 7)) snprintf(message, sizeof(message), "%s", line + 7);
    pthread_mutex_unlock(&lock);
}

static void *check_main(void *arg) {
    int r = setup_run(installer(), "--check", on_line);
    pthread_mutex_lock(&lock);
    state = r != 0 ? UPDATE_UNKNOWN : !latest[0] ? UPDATE_CURRENT : downloaded ? UPDATE_READY : UPDATE_AVAILABLE;
    pthread_mutex_unlock(&lock);
    return arg;
}

static void *download_main(void *arg) {
    int r = setup_run(installer(), "--download", on_line);
    pthread_mutex_lock(&lock);
    state = r == 0 ? UPDATE_READY : UPDATE_FAILED;
    pthread_mutex_unlock(&lock);
    return arg;
}

static void start(void *(*fn)(void *)) {
    pthread_t th;
    if (pthread_create(&th, NULL, fn, NULL) == 0) pthread_detach(th);
}

void update_check(void) {
    pthread_mutex_lock(&lock);
    bool go = state == UPDATE_NONE || state == UPDATE_CURRENT || state == UPDATE_UNKNOWN;
    if (go) state = UPDATE_CHECKING;
    pthread_mutex_unlock(&lock);
    if (go) start(check_main);
}

int update_state(void) {
    static bool asked;
    if (!asked) {
        asked = true;
        if (installer()[0]) update_check();
    }
    pthread_mutex_lock(&lock);
    int s = state;
    pthread_mutex_unlock(&lock);
    return s;
}

void update_start(void) {
    pthread_mutex_lock(&lock);
    bool go = state == UPDATE_AVAILABLE || state == UPDATE_FAILED;
    if (go) {
        state = UPDATE_RUNNING;
        percent = 0;
        snprintf(message, sizeof(message), "Starting");
    }
    pthread_mutex_unlock(&lock);
    if (go) start(download_main);
}

double update_progress(void) {
    pthread_mutex_lock(&lock);
    double p = percent / 100.0;
    pthread_mutex_unlock(&lock);
    return p < 0 ? 0 : p > 1 ? 1 : p;
}

void update_message(char *out, int outlen) {
    pthread_mutex_lock(&lock);
    snprintf(out, outlen, "%s", message);
    pthread_mutex_unlock(&lock);
}

// Copies for the main thread, the only one that draws
static const char *copied(const char *from, char *out, int outlen) {
    pthread_mutex_lock(&lock);
    snprintf(out, outlen, "%s", from);
    pthread_mutex_unlock(&lock);
    return out;
}

const char *update_current(void) { static char s[32]; return copied(current, s, sizeof(s)); }
const char *update_version(void) { static char s[32]; return copied(latest, s, sizeof(s)); }
const char *update_page(void) { static char s[512]; return copied(page, s, sizeof(s)); }

void update_replace(void) {
    char pid[32];
    snprintf(pid, sizeof(pid), "%d", (int)getpid());
    const char *script = installer();
    if (update_state() != UPDATE_READY || fork() != 0) return;
    setsid();   // it outlives the app
    int null = open("/dev/null", O_RDWR);
    for (int fd = 0; fd < 3; fd++) dup2(null, fd);
    execl(script, script, "--replace", pid, (char *)NULL);
    _exit(127);
}
