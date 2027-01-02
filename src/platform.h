// platform.h - OS integration: open files, play videos at a timestamp, native file dialogs
#ifndef ELECTRA_PLATFORM_H
#define ELECTRA_PLATFORM_H

#include "raylib.h"
#include <stdbool.h>

enum { DLG_FOLDER, DLG_VIDEOS, DLG_PDF };

void plat_open(const char *path_or_url);
// Shows the folder holding `path` in the file manager (on macOS, Finder with the file selected)
void plat_background(void);   // keep out of the user's way: a scripted run
void plat_reveal(const char *path);
extern const char *const PLAT_FILE_MANAGER;   // "Finder", "Explorer", ...


// Native file dialogs run on a background thread so the window keeps drawing.
// `tag` is returned with the result to tell callers which field asked.
bool plat_dialog_open(int kind, const char *prompt, int tag);
bool plat_dialog_busy(void);
// Returns true once when a dialog finishes; out holds newline-separated paths (empty if cancelled).
bool plat_dialog_result(int *tag, char *out, int outlen);

void plat_config_dir(char *out, int outlen);

// Native scroll and pinch input, accumulated between plat_gestures_take() calls. On macOS this reads
// AppKit events directly: exact point deltas (trackpad momentum included), whether the device is
// precise (trackpad / Magic Mouse) and whether a gesture is still in progress.
typedef struct {
    float dx, dy;        // points; positive dy moves the content down (scrolls towards the top)
    float magnify;       // pinch: zoom by (1 + magnify)
    bool precise;        // last scroll came from a trackpad-like device
    bool active;         // fingers on the trackpad or momentum still running
} PlatGestures;

bool plat_gestures_install(void);   // false where unsupported: use the toolkit's wheel instead
void plat_gestures_take(PlatGestures *out);

// Blends the native title bar into the app: transparent, painted with the given sRGB color, dark
// appearance. `native_window` is raylib's GetWindowHandle(). No-op outside macOS.
void plat_style_titlebar(void *native_window, unsigned char r, unsigned char g, unsigned char b);

// Sleeps until the next frame is due or an event arrives, whichever comes first. On macOS a click on
// the title bar or a window edge is dispatched immediately so window moves and resizes start without
// waiting for a frame. Content size in points (the app's own area of the window).
void plat_wait_events(double seconds, float content_w, float content_h);
// Calls draw() while the user drags a window edge (macOS blocks event polling meanwhile).
// draw() must render and present a frame without polling events.
void plat_on_live_resize(void *native_window, void (*draw)(void));
// App icon: Dock and app switcher on macOS, the window icon elsewhere
void plat_set_app_icon(Image img);
// Longest gap between the clicks of a double click, in seconds (the user's system setting on macOS)
double plat_double_click_interval(void);

// Keeps the computer from sleeping when idle: AWAKE_DISPLAY while a video plays (the screen stays
// on), AWAKE_SYSTEM during long work (a transcription, downloads: the screen may turn off), AWAKE_NONE
// otherwise. Cheap to call every frame: only a change of level reaches the OS. Closing the lid still
// sleeps the computer.
enum { AWAKE_NONE, AWAKE_SYSTEM, AWAKE_DISPLAY };
void plat_keep_awake(int level);
int plat_awake_level(void);   // what is held now (AWAKE_NONE where unsupported)

// Moves a file to the Trash (it can be put back from there). On failure err says why.
bool plat_trash(const char *path, char *err, int errlen);

// Files the system asks the app to open (Finder's Open With, a file dropped on the Dock icon). Call
// plat_accept_opened_files before the window is created, so files given at launch are caught too,
// then take them one at a time every frame. No-op where unsupported.
void plat_accept_opened_files(void);
bool plat_take_opened_file(char *out, int outlen);

#endif
