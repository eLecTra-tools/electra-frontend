// update.h - New versions of the app
//
// A release of eLecTra.app holds its installer (Contents/Resources/install.sh, packaging/install.sh).
// It asks GitHub for the latest release when the app starts, downloads it when the user says so, and
// replaces the app once it has quit. A build from source has no installer, and nothing here does anything.
#ifndef ELECTRA_UPDATE_H
#define ELECTRA_UPDATE_H

enum { UPDATE_NONE, UPDATE_CHECKING, UPDATE_CURRENT, UPDATE_UNKNOWN /* e.g. offline */,
       UPDATE_AVAILABLE, UPDATE_RUNNING, UPDATE_FAILED, UPDATE_READY };

int update_state(void);              // UPDATE_NONE without an installer; the first call starts checking
void update_check(void);             // look again
void update_start(void);             // download the new version, in the background
double update_progress(void);        // 0..1
void update_message(char *out, int outlen);   // the step it is at, or why it failed
const char *update_current(void);    // this app's version, and the new one ("" until known)
const char *update_version(void);
const char *update_page(void);       // the web page of the latest release
void update_replace(void);           // UPDATE_READY: call last; when this process ends, the new version opens

#endif
