// web_none.c - web.h where no embedded browser exists yet (Linux, Windows): the Courses view
// explains that signing in is not available there. See PORTING.md.
#ifndef __APPLE__
#include "web.h"

bool web_supported(void) { return false; }
bool web_start(const char *url, const char *want, const char *js, const char *arg, bool may_sign_in, double timeout) { return false; }
WebState web_poll(char **result) { return WEB_IDLE; }
bool web_at(const char *want) { return false; }
void web_keep_sessions(const char *path, const char *domains) {}
void web_save_sessions(void) {}
void web_add_hop(const char *from, const char *to) {}
int web_download(const char *url, const char *path) { return 0; }
WebState web_download_poll(int handle, double *progress, char *msg, int msglen) { return WEB_FAILED; }
void web_download_cancel(int handle) {}
bool web_signing_in(void) { return false; }
void web_cancel(void) {}
void web_blank(void) {}
void web_sign_out(void) {}
#else
typedef int web_none_unused;   // macOS: web_mac.m
#endif
