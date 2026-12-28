// config.h - eLecTra's settings, shared with the electra command: ${XDG_CONFIG_HOME:-~/.config}/eLecTra/config
//
// KEY=VALUE lines. electra reads the LLM keys (llm_config.py writes them too); the course keys say
// how a recording or a course's documents reach a transcription. Saving rewrites only the keys
// below: comments and keys this file does not know stay as they were.
//
//   LLM_CLI=claude                   claude, gemini, agy or custom
//   LLM_COMMAND=claude -p --tools ""
//   LLM_PROMPT_MODE=stdin            stdin: the prompt goes to the command's input; arg: last argument
//   LLM_MODEL=opus                   which model and effort it writes with, for claude and agy (not
//   LLM_EFFORT=high                  written: the tool's own); of another tool, they are dropped
//   RECORDINGS=stream                stream: audio read from Webex while transcribing, nothing kept
//                                    download: the video is saved in the course folder
//   DOCUMENTS=download               download: the course's PDFs are saved in the course folder
//                                    stream: fetched for each transcription into a temporary folder
#ifndef ELECTRA_CONFIG_H
#define ELECTRA_CONFIG_H

#include <stdbool.h>

typedef struct {
    char llm_cli[32];          // "" when no LLM is configured yet
    char llm_command[512];
    char llm_mode[8];          // "stdin" or "arg"
    char llm_model[64];        // "" the tool's own
    char llm_effort[16];
    bool stream_recordings;    // RECORDINGS=stream (the default)
    bool stream_documents;     // DOCUMENTS=stream (the default is download)
} Config;

typedef struct {
    const char *name, *command, *mode, *title, *desc;
} LlmPreset;

extern const LlmPreset LLM_PRESETS[];   // the same presets as llm_config.py
extern const int LLM_NPRESETS;
extern Config CFG;                      // the app's copy

void config_defaults(Config *c);
bool config_load(Config *c, const char *path);   // false when there is no file (defaults stay)
bool config_save(const Config *c, const char *path, char *err, int errlen);
void config_use_preset(Config *c, const char *name);   // "custom" keeps the command, mode
const char *config_llm_title(const Config *c);          // "Claude Code", "not configured", ...

#endif
