// llm.h - What the tool that writes the notes offers (models, effort levels) and how much of its
// limits is left, as `electra --llm-info` tells it (for Claude Code and agy)
//
// Asking takes a few seconds and costs nothing; it runs in the background.
#ifndef ELECTRA_LLM_H
#define ELECTRA_LLM_H

#include <stdbool.h>

#define LLM_MAX_MODELS 32
#define LLM_MAX_USAGE 12

typedef struct {
    char id[64], title[64];
    char group[48];          // whose limits it counts against ("": the only ones)
    char efforts[64];        // "low,medium,high" ("": it has none)
} LlmModel;

typedef struct {
    char group[48], name[48];   // "5 hours", "Week"
    int left;                   // percent
    char reset[48];             // "tomorrow at 13:45", "" unknown
} LlmUsage;

typedef struct {
    LlmModel models[LLM_MAX_MODELS];
    int nmodels;
    LlmUsage usage[LLM_MAX_USAGE];
    int nusage;
    char def_model[64], def_effort[16];   // the tool's own choice, used when none is made here ("" unknown)
} LlmInfo;

bool llm_has_options(const char *cli);   // claude, agy

// Asks electra (a command or a path) about cli. While one question is out, the next one waits.
void llm_ask(const char *electra, const char *cli);
bool llm_asking(void);
double llm_asked_at(const char *cli);   // GetTime of the last answer for cli, -1 none
const LlmInfo *llm_info(const char *cli);   // main thread: the last answer for cli, empty until there is one

const LlmModel *llm_model(const LlmInfo *info, const char *id);   // "": the tool's own; NULL unknown
bool llm_effort_ok(const LlmModel *m, const char *effort);

#endif
