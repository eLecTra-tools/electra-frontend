// setup.h - The electra that comes inside the app, and the one-time download of what it needs
//
// A release of eLecTra.app holds the electra pipeline and its tools (Contents/Resources/backend).
// LaTeX and the speech model are downloaded on request with `electra --setup`; `electra --check`
// says what is missing. Without a bundled electra (a build from source) nothing here does anything.
#ifndef ELECTRA_SETUP_H
#define ELECTRA_SETUP_H

#include <stdbool.h>

enum { SETUP_NONE, SETUP_CHECKING, SETUP_NEEDED, SETUP_RUNNING, SETUP_FAILED, SETUP_READY };

// The bundled electra's path, "" when there is none ($ELECTRA_BUNDLED: another one, for tests)
const char *setup_bundled(void);
// What to run for the form's electra command: the bundled one for plain "electra"
const char *setup_electra(const char *command);

int setup_state(void);           // SETUP_NONE without a bundled electra; the first call starts checking
int setup_missing_mb(void);      // SETUP_NEEDED: how much is to download
void setup_start(void);          // download it, in the background
double setup_progress(void);     // 0..1
void setup_message(char *out, int outlen);   // the step it is at, or why it failed

// Runs a script with one option; its output, line by line, goes to `each`. Returns its exit status.
int setup_run(const char *script, const char *option, void (*each)(const char *line));

#endif
