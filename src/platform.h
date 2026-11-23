// platform.h - OS integration: open files, play videos at a timestamp, native file dialogs
#ifndef ELECTRA_PLATFORM_H
#define ELECTRA_PLATFORM_H

#include <stdbool.h>

enum { DLG_FOLDER, DLG_VIDEOS, DLG_PDF };

void plat_open(const char *path_or_url);

// Launches an external player seeking to `seconds`. msg receives a status line for the UI.
bool plat_play_video(const char *path, double seconds, char *msg, int msglen);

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

#endif
