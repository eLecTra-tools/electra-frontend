// config.c - The settings file shared with electra (see config.h)
#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const LlmPreset LLM_PRESETS[] = {
    { "claude", "claude -p --tools \"\"", "stdin", "Claude Code", "claude -p, with its tools turned off" },
    { "gemini", "gemini -p", "arg", "Gemini CLI", "gemini -p <prompt>" },
    { "agy", "agy --prompt", "arg", "agy", "agy --prompt <prompt>" },
};
const int LLM_NPRESETS = sizeof(LLM_PRESETS) / sizeof(LLM_PRESETS[0]);

Config CFG;

void config_defaults(Config *c) {
    memset(c, 0, sizeof(*c));
    snprintf(c->llm_mode, sizeof(c->llm_mode), "stdin");
    c->stream_recordings = true;
    c->stream_documents = false;
}

static void trim(char *s) {
    char *p = s;
    while (*p == ' ' || *p == '\t') p++;
    memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) s[--n] = '\0';
}

bool config_load(Config *c, const char *path) {
    config_defaults(c);
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        trim(line);
        char *eq = strchr(line, '=');
        if (line[0] == '#' || !eq) continue;
        *eq = '\0';
        char *k = line, *v = eq + 1;
        trim(k);
        trim(v);
        if (!strcmp(k, "LLM_CLI")) snprintf(c->llm_cli, sizeof(c->llm_cli), "%s", v);
        else if (!strcmp(k, "LLM_COMMAND")) snprintf(c->llm_command, sizeof(c->llm_command), "%s", v);
        else if (!strcmp(k, "LLM_PROMPT_MODE") && (!strcmp(v, "stdin") || !strcmp(v, "arg"))) snprintf(c->llm_mode, sizeof(c->llm_mode), "%s", v);
        else if (!strcmp(k, "LLM_MODEL")) snprintf(c->llm_model, sizeof(c->llm_model), "%s", v);
        else if (!strcmp(k, "LLM_EFFORT")) snprintf(c->llm_effort, sizeof(c->llm_effort), "%s", v);
        else if (!strcmp(k, "RECORDINGS")) c->stream_recordings = strcmp(v, "download") != 0;
        else if (!strcmp(k, "DOCUMENTS")) c->stream_documents = !strcmp(v, "stream");
    }
    fclose(f);
    if (!c->llm_command[0]) c->llm_cli[0] = '\0';   // electra would ask again
    return true;
}

static const char *KEYS[] = { "LLM_CLI", "LLM_COMMAND", "LLM_PROMPT_MODE", "LLM_MODEL", "LLM_EFFORT", "RECORDINGS", "DOCUMENTS" };
enum { NKEYS = sizeof(KEYS) / sizeof(KEYS[0]) };

// The value of key i, or NULL when it is not written (no LLM chosen)
static const char *value_of(const Config *c, int i) {
    switch (i) {
    case 0: return c->llm_cli[0] ? c->llm_cli : NULL;
    case 1: return c->llm_cli[0] ? c->llm_command : NULL;
    case 2: return c->llm_cli[0] ? c->llm_mode : NULL;
    case 3: return c->llm_cli[0] && c->llm_model[0] ? c->llm_model : NULL;
    case 4: return c->llm_cli[0] && c->llm_effort[0] ? c->llm_effort : NULL;
    case 5: return c->stream_recordings ? "stream" : "download";
    default: return c->stream_documents ? "stream" : "download";
    }
}

static int key_of(const char *line) {
    const char *p = line;
    while (*p == ' ' || *p == '\t') p++;
    for (int i = 0; i < NKEYS; i++) {
        size_t n = strlen(KEYS[i]);
        if (!strncmp(p, KEYS[i], n)) {
            const char *q = p + n;
            while (*q == ' ' || *q == '\t') q++;
            if (*q == '=') return i;
        }
    }
    return -1;
}

bool config_save(const Config *c, const char *path, char *err, int errlen) {
    // the old file's lines, with the known keys replaced in place
    size_t cap = 4096, len = 0;
    char *out = malloc(cap);
    if (!out) return false;
    out[0] = '\0';
    bool written[NKEYS] = { false };
    FILE *f = fopen(path, "r");
    char line[1024];
    bool any = false;
    while (f && fgets(line, sizeof(line), f)) {
        int k = key_of(line);
        char repl[1100];
        const char *text = line;
        if (k >= 0) {
            if (written[k] || !value_of(c, k)) continue;   // dropped (duplicate, or no longer set)
            written[k] = true;
            snprintf(repl, sizeof(repl), "%s=%s\n", KEYS[k], value_of(c, k));
            text = repl;
        }
        size_t n = strlen(text);
        bool nl = n && text[n - 1] == '\n';
        if (len + n + 2 > cap) {
            cap = (len + n + 2) * 2;
            char *grown = realloc(out, cap);
            if (!grown) {
                free(out);
                fclose(f);
                return false;
            }
            out = grown;
        }
        memcpy(out + len, text, n);
        len += n;
        if (!nl) out[len++] = '\n';
        out[len] = '\0';
        any = true;
    }
    if (f) fclose(f);
    FILE *tmp_f;
    char tmp[2100];
    snprintf(tmp, sizeof(tmp), "%s.new", path);
    if (!(tmp_f = fopen(tmp, "w"))) {
        snprintf(err, errlen, "Cannot write %s", path);
        free(out);
        return false;
    }
    if (!any) fputs("# eLecTra configuration (shared by the app and the electra command)\n", tmp_f);
    fputs(out, tmp_f);
    for (int k = 0; k < NKEYS; k++)
        if (!written[k] && value_of(c, k)) fprintf(tmp_f, "%s=%s\n", KEYS[k], value_of(c, k));
    free(out);
    bool ok = fclose(tmp_f) == 0 && rename(tmp, path) == 0;
    if (!ok) {
        snprintf(err, errlen, "Cannot write %s", path);
        remove(tmp);
    }
    return ok;
}

void config_use_preset(Config *c, const char *name) {
    if (strcmp(c->llm_cli, name) != 0) c->llm_model[0] = c->llm_effort[0] = '\0';   // another tool's
    for (int i = 0; i < LLM_NPRESETS; i++) {
        if (strcmp(LLM_PRESETS[i].name, name) != 0) continue;
        snprintf(c->llm_cli, sizeof(c->llm_cli), "%s", name);
        snprintf(c->llm_command, sizeof(c->llm_command), "%s", LLM_PRESETS[i].command);
        snprintf(c->llm_mode, sizeof(c->llm_mode), "%s", LLM_PRESETS[i].mode);
        return;
    }
    snprintf(c->llm_cli, sizeof(c->llm_cli), "custom");
}

const char *config_llm_title(const Config *c) {
    if (!c->llm_cli[0]) return "not configured";
    for (int i = 0; i < LLM_NPRESETS; i++)
        if (!strcmp(LLM_PRESETS[i].name, c->llm_cli)) return LLM_PRESETS[i].title;
    return "Custom command";
}
