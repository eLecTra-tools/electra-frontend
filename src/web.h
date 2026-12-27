// web.h - A hidden browser for sites behind a university sign-in (macOS: WebKit)
//
// One task at a time: open a page, wait until the address contains a given text (redirects and
// single sign-on hops happen on the way), then run a script in that page and hand back the string
// it returns. When the browser stops on a sign-in page instead, a window shows it so the user can
// sign in (SPID, CIE, second factor) themselves; the window hides again once the task's page is
// reached. Cookies persist between runs, so signing in is needed only when the session ends.
//
// Everything runs on the main thread: start a task, then poll it every frame.
#ifndef ELECTRA_WEB_H
#define ELECTRA_WEB_H

#include <stdbool.h>

typedef enum { WEB_IDLE, WEB_BUSY, WEB_DONE, WEB_FAILED, WEB_SIGN_IN } WebState;

bool web_supported(void);

// url: page to open (NULL: run in the current page). want: text the final address must contain.
// js: the body of an async function; `arg` is available in it as a string; it returns a string.
// may_sign_in: a stop on a sign-in page opens the sign-in window; otherwise the task ends with
// WEB_SIGN_IN. Fails if no page matching `want` is reached within timeout seconds (not counting
// the time the sign-in window is open) or if the user closes the sign-in window.
#define WEB_CANCELLED "Sign-in cancelled"   // the message when the user closes the sign-in window
bool web_start(const char *url, const char *want, const char *js, const char *arg, bool may_sign_in, double timeout);

// WEB_DONE: *result is the script's string; WEB_FAILED / WEB_SIGN_IN: *result is a message. The
// caller frees it, and the browser is idle again.
WebState web_poll(char **result);

// When a page whose host+path contains `from` settles, go to `to` without asking: a sign-in page
// whose only choice is a link to the single sign-on (which may then pass without the user)
void web_add_hop(const char *from, const char *to);

// Downloads url with the browser's session into `path` (folders are created; an existing file is
// replaced once the download completes). Returns a handle > 0, or 0 when it cannot start.
int web_download(const char *url, const char *path);
// WEB_BUSY with *progress in 0..1 (-1 while the size is unknown), WEB_DONE, or WEB_FAILED with the
// reason in msg. After DONE or FAILED the handle is gone.
WebState web_download_poll(int handle, double *progress, char *msg, int msglen);
void web_download_cancel(int handle);

// Session cookies (sign-ins that end when a browser quits) are kept in `path` between runs, for
// cookies of the domains listed in `domains` (comma separated). Call before the first task.
void web_keep_sessions(const char *path, const char *domains);
void web_save_sessions(void);    // now (also done after each task), e.g. before quitting

bool web_at(const char *want);   // idle on a loaded page whose address contains `want`
bool web_signing_in(void);       // the sign-in window is open, waiting for the user
void web_cancel(void);
void web_blank(void);            // leaves the current page (stops players, frees memory)
void web_sign_out(void);         // forgets every cookie and session of the hidden browser

#endif
