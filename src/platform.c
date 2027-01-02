// platform.c - OS integration: open files, play videos at a timestamp, native file dialogs
#include "platform.h"
#include "resample.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __APPLE__
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <time.h>
#endif
#ifndef _WIN32
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

void plat_config_dir(char *out, int outlen) {
    const char *xdg = getenv("XDG_CONFIG_HOME");
    const char *home = getenv("HOME");
    if (xdg && xdg[0]) snprintf(out, outlen, "%s/eLecTra", xdg);
    else snprintf(out, outlen, "%s/.config/eLecTra", home ? home : ".");
}

#ifdef __APPLE__
// Plain C calls into AppKit through the Objective-C runtime (objc_msgSend must be cast to each signature)
void plat_style_titlebar(void *native_window, unsigned char r, unsigned char g, unsigned char b) {
    id win = (id)native_window;
    if (!win) return;
    ((void (*)(id, SEL, BOOL))objc_msgSend)(win, sel_registerName("setTitlebarAppearsTransparent:"), YES);
    id color = ((id (*)(id, SEL, double, double, double, double))objc_msgSend)(
        (id)objc_getClass("NSColor"), sel_registerName("colorWithSRGBRed:green:blue:alpha:"), r / 255.0, g / 255.0, b / 255.0, 1.0);
    ((void (*)(id, SEL, id))objc_msgSend)(win, sel_registerName("setBackgroundColor:"), color);
    // light title text and traffic-light outlines, whatever the system theme
    id name = ((id (*)(id, SEL, const char *))objc_msgSend)((id)objc_getClass("NSString"), sel_registerName("stringWithUTF8String:"),
                                                             "NSAppearanceNameDarkAqua");
    id dark = ((id (*)(id, SEL, id))objc_msgSend)((id)objc_getClass("NSAppearance"), sel_registerName("appearanceNamed:"), name);
    if (dark) ((void (*)(id, SEL, id))objc_msgSend)(win, sel_registerName("setAppearance:"), dark);
}
// AppKit event types, masks and phases (NSEvent.h)
enum { NS_LEFT_MOUSE_DOWN = 1, NS_SCROLL_WHEEL = 22, NS_MAGNIFY = 30 };
enum { PHASE_BEGAN = 1, PHASE_STATIONARY = 2, PHASE_CHANGED = 4, PHASE_MAY_BEGIN = 32 };

// Written by the event monitor and read by plat_gestures_take, both on the main thread
static struct {
    double dx, dy;               // mouse wheel: applied as it comes
    Resampler scroll, magnify;   // trackpad: resampled to the frame clock (see resample.h)
    FrameClock clock;
    bool precise;
    unsigned long phase, momentum;
} G;

#define MSG(ret, obj, sel) ((ret (*)(id, SEL))objc_msgSend)((obj), sel_registerName(sel))

void plat_background(void) {   // no Dock icon, never the active application
    id app = MSG(id, (id)objc_getClass("NSApplication"), "sharedApplication");
    ((BOOL (*)(id, SEL, long))objc_msgSend)(app, sel_registerName("setActivationPolicy:"), 1);   // accessory
}

static id nsstring(const char *s) {
    return ((id (*)(id, SEL, const char *))objc_msgSend)((id)objc_getClass("NSString"), sel_registerName("stringWithUTF8String:"), s);
}

// The clock of NSEvent.timestamp: seconds since boot, not counting sleep
static double uptime(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9; }

// When the event happened; its arrival time if the timestamp looks off
static double event_time(id ev) {
    double t = MSG(double, ev, "timestamp"), now = uptime();
    return (now - t < -0.002 || now - t > 0.25) ? now : t;
}

bool plat_gestures_install(void) {
    id (^handler)(id) = ^id(id ev) {
        unsigned long type = MSG(unsigned long, ev, "type");
        if (type == NS_SCROLL_WHEEL) {
            double dx = MSG(double, ev, "scrollingDeltaX"), dy = MSG(double, ev, "scrollingDeltaY");
            G.precise = MSG(BOOL, ev, "hasPreciseScrollingDeltas");
            G.phase = MSG(unsigned long, ev, "phase");
            G.momentum = MSG(unsigned long, ev, "momentumPhase");
            if (G.precise) {
                rs_add(&G.scroll, event_time(ev), dx, dy);
            } else {
                G.dx += dx;
                G.dy += dy;
            }
        } else if (type == NS_MAGNIFY) {
            rs_add(&G.magnify, event_time(ev), MSG(double, ev, "magnification"), 0);
        }
        return ev;   // the event still reaches the window as usual
    };
    unsigned long long mask = (1ULL << NS_SCROLL_WHEEL) | (1ULL << NS_MAGNIFY);
    id monitor = ((id (*)(id, SEL, unsigned long long, id))objc_msgSend)(
        (id)objc_getClass("NSEvent"), sel_registerName("addLocalMonitorForEventsMatchingMask:handler:"), mask, (id)handler);
    return monitor != NULL;
}

void plat_gestures_take(PlatGestures *out) {
    id screen = MSG(id, (id)objc_getClass("NSScreen"), "mainScreen");
    long fps = screen ? MSG(long, screen, "maximumFramesPerSecond") : 60;   // 120 on ProMotion
    double now = fc_tick(&G.clock, uptime(), 1.0 / (fps > 0 ? fps : 60)), sx, sy, mag, unused;
    rs_take(&G.scroll, now, &sx, &sy);
    rs_take(&G.magnify, now, &mag, &unused);
    bool touching = G.phase & (PHASE_BEGAN | PHASE_STATIONARY | PHASE_CHANGED | PHASE_MAY_BEGIN);
    bool coasting = G.momentum & (PHASE_BEGAN | PHASE_STATIONARY | PHASE_CHANGED);
    *out = (PlatGestures){ (float)(G.dx + sx), (float)(G.dy + sy), (float)mag, G.precise,
                           touching || coasting || rs_pending(&G.scroll) || rs_pending(&G.magnify) };
    G.dx = G.dy = 0;
}

// Waits for the next event (without taking it from the queue) for at most `seconds`. A click on the
// title bar or a window edge is handed to AppKit right away, so moving and resizing start at once
// instead of after the next frame; everything else is left for the toolkit's own event polling.
void plat_wait_events(double seconds, float content_w, float content_h) {
    id app = MSG(id, (id)objc_getClass("NSApplication"), "sharedApplication");
    id until = ((id (*)(id, SEL, double))objc_msgSend)((id)objc_getClass("NSDate"), sel_registerName("dateWithTimeIntervalSinceNow:"), seconds);
    static id mode;
    if (!mode) mode = ((id (*)(id, SEL))objc_msgSend)(nsstring("kCFRunLoopDefaultMode"), sel_registerName("retain"));   // NSDefaultRunLoopMode
    SEL next = sel_registerName("nextEventMatchingMask:untilDate:inMode:dequeue:");
    typedef id (*NextFn)(id, SEL, unsigned long long, id, id, BOOL);
    id ev = ((NextFn)objc_msgSend)(app, next, ~0ULL, until, mode, NO);
    if (!ev || MSG(unsigned long, ev, "type") != NS_LEFT_MOUSE_DOWN || !MSG(id, ev, "window")) return;
    typedef struct { double x, y; } Point;   // NSPoint
    Point p = MSG(Point, ev, "locationInWindow");   // window coordinates, origin at the bottom left
    if (p.x >= 0 && p.x < content_w && p.y >= 0 && p.y < content_h) return;   // inside the app's own area
    ev = ((NextFn)objc_msgSend)(app, next, 1ULL << NS_LEFT_MOUSE_DOWN, MSG(id, (id)objc_getClass("NSDate"), "distantPast"), mode, YES);
    if (ev) ((void (*)(id, SEL, id))objc_msgSend)(app, sel_registerName("sendEvent:"), ev);
}

// AppKit resizes the window in a loop of its own, during which the toolkit's event polling doesn't
// return; redraw from its resize notifications instead
void plat_on_live_resize(void *native_window, void (*draw)(void)) {
    id win = (id)native_window;
    if (!win) return;
    void (^block)(id) = ^(id note) {
        if (MSG(BOOL, win, "inLiveResize")) draw();
    };
    id center = MSG(id, (id)objc_getClass("NSNotificationCenter"), "defaultCenter");
    ((id (*)(id, SEL, id, id, id, id))objc_msgSend)(center, sel_registerName("addObserverForName:object:queue:usingBlock:"),
                                                     nsstring("NSWindowDidResizeNotification"), win, NULL, (id)block);
}

// Dock and app switcher icon (windows have no icons of their own on macOS)
void plat_set_app_icon(Image img) {
    int size = 0;
    unsigned char *png = ExportImageToMemory(img, ".png", &size);
    if (!png) return;
    id data = ((id (*)(id, SEL, const void *, unsigned long))objc_msgSend)((id)objc_getClass("NSData"), sel_registerName("dataWithBytes:length:"), png, (unsigned long)size);
    MemFree(png);
    id image = MSG(id, (id)objc_getClass("NSImage"), "alloc");
    image = ((id (*)(id, SEL, id))objc_msgSend)(image, sel_registerName("initWithData:"), data);
    if (!image) return;
    id app = MSG(id, (id)objc_getClass("NSApplication"), "sharedApplication");
    ((void (*)(id, SEL, id))objc_msgSend)(app, sel_registerName("setApplicationIconImage:"), image);
}

double plat_double_click_interval(void) {
    double (*fn)(id, SEL) = (double (*)(id, SEL))objc_msgSend;
    double t = fn((id)objc_getClass("NSEvent"), sel_registerName("doubleClickInterval"));
    return t > 0.1 && t < 5 ? t : 0.5;
}

// A power assertion, as `pmset -g assertions` lists it under the app's name
static IOPMAssertionID awake_id;
static int awake_level;

void plat_keep_awake(int level) {
    if (level == awake_level) return;
    if (awake_level != AWAKE_NONE) IOPMAssertionRelease(awake_id);
    awake_level = AWAKE_NONE;
    if (level == AWAKE_NONE) return;
    CFStringRef type = level == AWAKE_DISPLAY ? kIOPMAssertionTypePreventUserIdleDisplaySleep : kIOPMAssertionTypePreventUserIdleSystemSleep;
    CFStringRef why = level == AWAKE_DISPLAY ? CFSTR("eLecTra is playing a lecture recording")
                                             : CFSTR("eLecTra is transcribing or downloading");
    if (IOPMAssertionCreateWithName(type, kIOPMAssertionLevelOn, why, &awake_id) == kIOReturnSuccess) awake_level = level;
}

int plat_awake_level(void) { return awake_level; }

// GLFW's application delegate gets an application:openURLs: method: AppKit hands it the files of
// "open" Apple events (Finder, the Dock, `open -a`). Paths wait in a small queue for the main loop.
#define MAX_OPENED 16
static char opened[MAX_OPENED][2048];
static int nopened;

static void open_urls(id self, SEL cmd, id app, id urls) {
    (void)self; (void)cmd; (void)app;
    unsigned long n = MSG(unsigned long, urls, "count");
    for (unsigned long i = 0; i < n && nopened < MAX_OPENED; i++) {
        id url = ((id (*)(id, SEL, unsigned long))objc_msgSend)(urls, sel_registerName("objectAtIndex:"), i);
        if (!MSG(BOOL, url, "isFileURL")) continue;
        const char *p = MSG(const char *, MSG(id, url, "path"), "UTF8String");
        if (p && p[0]) snprintf(opened[nopened++], sizeof(opened[0]), "%s", p);
    }
}

void plat_accept_opened_files(void) {
    Class c = objc_getClass("GLFWApplicationDelegate");
    if (c) class_addMethod(c, sel_registerName("application:openURLs:"), (IMP)open_urls, "v@:@@");
}

bool plat_take_opened_file(char *out, int outlen) {
    if (!nopened) return false;
    snprintf(out, outlen, "%s", opened[0]);
    memmove(opened[0], opened[1], sizeof(opened[0]) * (--nopened));
    return true;
}

bool plat_trash(const char *path, char *err, int errlen) {
    id fm = MSG(id, (id)objc_getClass("NSFileManager"), "defaultManager");
    id url = ((id (*)(id, SEL, id))objc_msgSend)((id)objc_getClass("NSURL"), sel_registerName("fileURLWithPath:"), nsstring(path));
    id error = NULL;
    BOOL ok = ((BOOL (*)(id, SEL, id, id *, id *))objc_msgSend)(fm, sel_registerName("trashItemAtURL:resultingItemURL:error:"), url,
                                                                  NULL, &error);
    if (!ok) {
        const char *why = error ? MSG(const char *, MSG(id, error, "localizedDescription"), "UTF8String") : NULL;
        snprintf(err, errlen, "%s", why ? why : "it could not be moved to the Trash");
    }
    return ok;
}
#else

void plat_background(void) {}
void plat_style_titlebar(void *native_window, unsigned char r, unsigned char g, unsigned char b) {
    (void)native_window; (void)r; (void)g; (void)b;
}
bool plat_gestures_install(void) { return false; }
void plat_gestures_take(PlatGestures *out) { *out = (PlatGestures){ 0 }; }
void plat_wait_events(double seconds, float content_w, float content_h) { WaitTime(seconds); }
void plat_on_live_resize(void *native_window, void (*draw)(void)) {}
void plat_set_app_icon(Image img) { SetWindowIcon(img); }
double plat_double_click_interval(void) { return 0.4; }   // TODO: GetDoubleClickTime() on Windows, the GTK setting on Linux
// TODO: SetThreadExecutionState on Windows; org.freedesktop.ScreenSaver.Inhibit (D-Bus) on Linux
void plat_keep_awake(int level) { (void)level; }
int plat_awake_level(void) { return AWAKE_NONE; }
void plat_accept_opened_files(void) {}
bool plat_take_opened_file(char *out, int outlen) { (void)out; (void)outlen; return false; }
// TODO: `gio trash` (or the XDG trash spec) on Linux; SHFileOperation with FOF_ALLOWUNDO on Windows
bool plat_trash(const char *path, char *err, int errlen) {
    (void)path;
    snprintf(err, errlen, "moving files to the trash is not supported here yet");
    return false;
}
#endif

#ifdef _WIN32

#include <windows.h>
#include <shellapi.h>

void plat_open(const char *path) { ShellExecuteA(NULL, "open", path, NULL, NULL, SW_SHOWNORMAL); }

const char *const PLAT_FILE_MANAGER = "Explorer";

void plat_reveal(const char *path) {
    char args[2200];
    snprintf(args, sizeof(args), "/select,\"%s\"", path);
    ShellExecuteA(NULL, "open", "explorer.exe", args, NULL, SW_SHOWNORMAL);
}

bool plat_dialog_open(int kind, const char *prompt, int tag) { (void)kind; (void)prompt; (void)tag; return false; }
bool plat_dialog_busy(void) { return false; }
bool plat_dialog_result(int *tag, char *out, int outlen) { (void)tag; (void)out; (void)outlen; return false; }

#else

/* ---------------------------------------------------------------- spawning */

// Double fork so the launched app is reparented to init and never becomes a zombie
static void spawn_detached(const char *const argv[]) {
    pid_t pid = fork();
    if (pid < 0) return;
    if (pid == 0) {
        if (fork() == 0) {
            setsid();
            int devnull = open("/dev/null", O_RDWR);
            if (devnull >= 0) {
                dup2(devnull, STDIN_FILENO);
                dup2(devnull, STDOUT_FILENO);
                dup2(devnull, STDERR_FILENO);
            }
            execvp(argv[0], (char *const *)argv);
            _exit(127);
        }
        _exit(0);
    }
    waitpid(pid, NULL, 0);
}

void plat_open(const char *path) {
#ifdef __APPLE__
    const char *argv[] = { "open", path, NULL };
#else
    const char *argv[] = { "xdg-open", path, NULL };
#endif
    spawn_detached(argv);
}

#ifdef __APPLE__
const char *const PLAT_FILE_MANAGER = "Finder";

void plat_reveal(const char *path) {
    const char *argv[] = { "open", "-R", path, NULL };
    spawn_detached(argv);
}
#else
const char *const PLAT_FILE_MANAGER = "the file manager";

void plat_reveal(const char *path) {   // xdg-open has no "select": open the folder itself
    char dir[4096];
    snprintf(dir, sizeof(dir), "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash && slash != dir) *slash = '\0';
    const char *argv[] = { "xdg-open", dir, NULL };
    spawn_detached(argv);
}
#endif

/* ---------------------------------------------------------------- dialogs */

static struct {
    pthread_mutex_t lock;
    bool busy, done;
    int tag;
    char cmd[2048];
    char result[16384];
} D = { .lock = PTHREAD_MUTEX_INITIALIZER };

static void *dialog_thread(void *arg) {
    (void)arg;
    char buf[16384] = { 0 };
    size_t len = 0;
    FILE *p = popen(D.cmd, "r");
    if (p) {
        size_t n;
        while (len < sizeof(buf) - 1 && (n = fread(buf + len, 1, sizeof(buf) - 1 - len, p)) > 0) len += n;
        pclose(p);
    }
    buf[len] = '\0';
    pthread_mutex_lock(&D.lock);
    snprintf(D.result, sizeof(D.result), "%s", buf);
    D.done = true;
    pthread_mutex_unlock(&D.lock);
    return NULL;
}

static void shell_quote_into(char *out, size_t outlen, const char *s) {
    // AppleScript / shell-safe enough for our fixed prompts: drop quote characters
    size_t k = 0;
    for (; *s && k < outlen - 1; s++) {
        if (*s != '"' && *s != '\'' && *s != '\\') out[k++] = *s;
    }
    out[k] = '\0';
}

bool plat_dialog_open(int kind, const char *prompt, int tag) {
    pthread_mutex_lock(&D.lock);
    if (D.busy) {
        pthread_mutex_unlock(&D.lock);
        return false;
    }
    D.busy = true;
    D.done = false;
    D.tag = tag;
    pthread_mutex_unlock(&D.lock);

    char pr[256];
    shell_quote_into(pr, sizeof(pr), prompt);
#ifdef __APPLE__
    if (kind == DLG_FOLDER) {
        snprintf(D.cmd, sizeof(D.cmd),
                 "osascript -e 'POSIX path of (choose folder with prompt \"%s\")' 2>/dev/null", pr);
    } else {
        const char *types = kind == DLG_VIDEOS ? "{\"public.movie\", \"public.audio\"}" : "{\"com.adobe.pdf\"}";
        const char *multi = kind == DLG_VIDEOS ? " with multiple selections allowed" : "";
        snprintf(D.cmd, sizeof(D.cmd),
                 "osascript -e 'set fs to (choose file with prompt \"%s\" of type %s%s)' "
                 "-e 'if class of fs is not list then set fs to {fs}' "
                 "-e 'set out to \"\"' "
                 "-e 'repeat with f in fs' -e 'set out to out & POSIX path of f & linefeed' -e 'end repeat' "
                 "-e 'return out' 2>/dev/null",
                 pr, types, multi);
    }
#else
    if (kind == DLG_FOLDER) {
        snprintf(D.cmd, sizeof(D.cmd), "zenity --file-selection --directory --title='%s' 2>/dev/null", pr);
    } else if (kind == DLG_VIDEOS) {
        snprintf(D.cmd, sizeof(D.cmd),
                 "zenity --file-selection --multiple --separator='\n' --title='%s' "
                 "--file-filter='Videos | *.mp4 *.mkv *.mov *.m4v *.webm *.avi *.mp3 *.m4a *.wav' 2>/dev/null", pr);
    } else {
        snprintf(D.cmd, sizeof(D.cmd),
                 "zenity --file-selection --title='%s' --file-filter='PDF | *.pdf' 2>/dev/null", pr);
    }
#endif
    pthread_t th;
    if (pthread_create(&th, NULL, dialog_thread, NULL) != 0) {
        pthread_mutex_lock(&D.lock);
        D.busy = false;
        pthread_mutex_unlock(&D.lock);
        return false;
    }
    pthread_detach(th);
    return true;
}

bool plat_dialog_busy(void) {
    pthread_mutex_lock(&D.lock);
    bool b = D.busy;
    pthread_mutex_unlock(&D.lock);
    return b;
}

bool plat_dialog_result(int *tag, char *out, int outlen) {
    pthread_mutex_lock(&D.lock);
    bool ready = D.busy && D.done;
    if (ready) {
        *tag = D.tag;
        snprintf(out, outlen, "%s", D.result);
        D.busy = false;
        D.done = false;
    }
    pthread_mutex_unlock(&D.lock);
    return ready;
}

#endif
