// session.h - What was open when the app quit, and where, opened again at the next start
//
// The window, the view, every tab in its place (a PDF's page and zoom, a video's time and zoomed
// region), the places Back returns to and the videos of the form, in <config folder>/session.
// It is saved now and then while the app runs too, so little is lost if it does not quit normally.
#ifndef ELECTRA_SESSION_H
#define ELECTRA_SESSION_H

#include <stdbool.h>

// The window's last place and size: false when there is none. Before the window is created.
bool session_window(int *x, int *y, int *w, int *h);
// Opens what the last session had. Files that are gone are left out; videos wait paused; recordings
// on Webex connect when their tab is shown, and the sign-in window opens only if they need it.
void session_restore(void);
void session_save(void);
void session_autosave(void);   // every frame: saves when something changed, at most every few seconds

#endif
