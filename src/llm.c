// llm.c - Models, effort levels and usage of the notes writer (see llm.h)
#include "llm.h"
#include "raylib.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { char electra[2048], cli[32]; } Question;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
// ---- protected by lock
static bool asking, again;
static Question next;        // asked while another question was out
static LlmInfo answer;
static char answer_cli[32];
static bool answered;        // a new answer the main thread has not taken

// ---- main thread
static LlmInfo info;
static char info_cli[32];
static double info_at = -1;

bool llm_has_options(const char *cli) { return !strcmp(cli, "claude") || !strcmp(cli, "agy"); }

static int fields(char *line, char **f, int max) {
    int n = 0;
    line[strcspn(line, "\r\n")] = '\0';
    for (char *p = line; p && n < max;) {
        f[n++] = p;
        p = strchr(p, '\t');
        if (p) *p++ = '\0';
    }
    return n;
}

static void parse(LlmInfo *in, char *line) {
    char *f[6];
    int n = fields(line, f, 6);
    if (!strcmp(f[0], "model") && n >= 5 && f[1][0] && in->nmodels < LLM_MAX_MODELS) {
        LlmModel *m = &in->models[in->nmodels++];
        snprintf(m->id, sizeof(m->id), "%s", f[1]);
        snprintf(m->title, sizeof(m->title), "%s", f[2]);
        snprintf(m->group, sizeof(m->group), "%s", f[3]);
        snprintf(m->efforts, sizeof(m->efforts), "%s", f[4]);
    } else if (!strcmp(f[0], "default") && n >= 3) {
        snprintf(in->def_model, sizeof(in->def_model), "%s", f[1]);
        snprintf(in->def_effort, sizeof(in->def_effort), "%s", f[2]);
    } else if (!strcmp(f[0], "usage") && n >= 5 && in->nusage < LLM_MAX_USAGE) {
        LlmUsage *u = &in->usage[in->nusage++];
        snprintf(u->group, sizeof(u->group), "%s", f[1]);
        snprintf(u->name, sizeof(u->name), "%s", f[2]);
        int left = atoi(f[3]);
        u->left = left < 0 ? 0 : left > 100 ? 100 : left;
        snprintf(u->reset, sizeof(u->reset), "%s", f[4]);
    }
}

static void quote(char *out, size_t cap, const char *s) {   // for the shell
    size_t n = strlen(out);
    if (n + 2 < cap) out[n++] = '\'';
    for (; *s && n + 6 < cap; s++) {
        if (*s == '\'') n += (size_t)snprintf(out + n, cap - n, "'\\''");
        else out[n++] = *s;
    }
    if (n + 1 < cap) out[n++] = '\'';
    out[n] = '\0';
}

static void *ask_main(void *arg) {
    Question q = *(Question *)arg;
    free(arg);
    for (;;) {
        // through the user's login shell, as the job runner does: an app started from Finder has
        // no PATH to electra and the tool
        const char *shell = getenv("SHELL");
        char cmd[8400] = "";
        quote(cmd, sizeof(cmd), shell && shell[0] ? shell : "/bin/bash");
        size_t n = strlen(cmd);
        snprintf(cmd + n, sizeof(cmd) - n, " -lc 'exec \"$0\" \"$@\"' ");
        quote(cmd, sizeof(cmd), q.electra);
        n = strlen(cmd);
        snprintf(cmd + n, sizeof(cmd) - n, " --llm-info 2>/dev/null </dev/null");
        LlmInfo got = { 0 };
        FILE *f = popen(cmd, "r");
        char line[512];
        while (f && fgets(line, sizeof(line), f)) parse(&got, line);
        if (f) pclose(f);

        pthread_mutex_lock(&lock);
        answer = got;
        snprintf(answer_cli, sizeof(answer_cli), "%s", q.cli);
        answered = true;
        bool more = again;
        if (more) q = next;
        again = false;
        asking = more;
        pthread_mutex_unlock(&lock);
        if (!more) return NULL;
    }
}

void llm_ask(const char *electra, const char *cli) {
    if (!llm_has_options(cli)) return;
    Question *q = calloc(1, sizeof(*q));
    if (!q) return;
    snprintf(q->electra, sizeof(q->electra), "%s", electra);
    snprintf(q->cli, sizeof(q->cli), "%s", cli);
    pthread_mutex_lock(&lock);
    bool start = !asking;
    asking = true;
    if (!start) {
        next = *q;
        again = true;
    }
    pthread_mutex_unlock(&lock);
    pthread_t th;
    if (start && pthread_create(&th, NULL, ask_main, q) == 0) {
        pthread_detach(th);
        return;
    }
    free(q);
    if (!start) return;
    pthread_mutex_lock(&lock);
    asking = false;
    pthread_mutex_unlock(&lock);
}

bool llm_asking(void) {
    pthread_mutex_lock(&lock);
    bool a = asking;
    pthread_mutex_unlock(&lock);
    return a;
}

static void take(void) {
    pthread_mutex_lock(&lock);
    if (answered) {
        bool same = !strcmp(info_cli, answer_cli);
        LlmInfo old = info;
        info = answer;
        if (same && !info.nmodels) memcpy(info.models, old.models, sizeof(old.models)), info.nmodels = old.nmodels;   // offline
        snprintf(info_cli, sizeof(info_cli), "%s", answer_cli);
        info_at = GetTime();
        answered = false;
    }
    pthread_mutex_unlock(&lock);
}

double llm_asked_at(const char *cli) {
    take();
    return !strcmp(cli, info_cli) ? info_at : -1;
}

const LlmInfo *llm_info(const char *cli) {
    static const LlmInfo none;
    take();
    return !strcmp(cli, info_cli) ? &info : &none;
}

const LlmModel *llm_model(const LlmInfo *in, const char *id) {
    if (!id[0]) id = in->def_model;
    for (int i = 0; id[0] && i < in->nmodels; i++) if (!strcmp(in->models[i].id, id)) return &in->models[i];
    return NULL;
}

bool llm_effort_ok(const LlmModel *m, const char *effort) {
    size_t n = strlen(effort);
    for (const char *p = m->efforts; n && *p;) {
        size_t len = strcspn(p, ",");
        if (len == n && !strncmp(p, effort, n)) return true;
        p += len + (p[len] == ',');
    }
    return false;
}
