// main.c - eLecTra GUI: transcription library viewer and front-end for the electra pipeline
#include "raylib.h"
#include "rlgl.h"

#include "app.h"
#include "config.h"
#include "control.h"
#include "courses.h"
#include "input.h"
#include "links.h"
#include "platform.h"
#include "llm.h"
#include "session.h"
#include "setup.h"
#include "update.h"
#include "ui.h"

#include <ctype.h>
#include <limits.h>
#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define STATUS_H 26.0f
#define TABBAR_H 40.0f
#define TOOLBAR_H 44.0f
#define CONTROLS_H 64.0f

enum { TAG_LIBRARY, TAG_SLIDES, TAG_OUTPUT, TAG_VIDEOS, TAG_PDF };

App A;
static bool hide_cursor;   // set while drawing when the video controls are hidden

// Mouse gestures on the video picture: a click toggles playback, double-clicking a side skips
// 10 s (each further click in the series 10 s more), holding plays at 3x until released
static struct {
    bool pressed, held;      // a press on the picture in progress; it became a hold
    double press_t;
    int press_side;          // -1 left half, 1 right half
    int clicks;              // clicks in the current series (0: none)
    double click_t;          // when the series' last click happened
    int click_side;
    Video *boost;            // the video sped up by a hold, NULL when none
    double boost_from;       // its speed before
    bool boost_paused;       // it was paused: pause again on release
    double skip_t, skip_total;   // feedback: the skips of the last second add up ("+30 s")
} PG;

/* ================================================================ helpers */

static Rectangle inset(Rectangle r, float d) { return (Rectangle){ r.x + d, r.y + d, r.width - 2 * d, r.height - 2 * d }; }

static void strip_slash(char *p) {
    size_t n = strlen(p);
    while (n > 1 && p[n - 1] == '/') p[--n] = '\0';
}

static void trim(char *s) {
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) s[--n] = '\0';
    size_t k = 0;
    while (s[k] && isspace((unsigned char)s[k])) k++;
    if (k) memmove(s, s + k, n - k + 1);
}

static void make_abs(const char *in, char *out, int outlen) {
    const char *home = getenv("HOME");
    char cwd[PATH_LEN];
    if (in[0] == '~' && home) snprintf(out, outlen, "%s%s", home, in + 1);
    else if (in[0] == '/' || !getcwd(cwd, sizeof(cwd))) snprintf(out, outlen, "%s", in);
    else snprintf(out, outlen, "%s/%s", cwd, in);
    strip_slash(out);
    char real[PATH_MAX];
    if (realpath(out, real)) snprintf(out, outlen, "%s", real);   // canonical, so a file is never opened twice
}

static const char *base_name(const char *p) {
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

#define ZOOM_SPLIT 0.57f   // (experimental) the video's share of the width beside a zoomed region
static float clamp_split(float f) { return f < 0.25f ? 0.25f : f > 0.8f ? 0.8f : f; }

static void fmt_clock(double s, char *out, int outlen) {
    int t = s > 0 ? (int)s : 0;
    if (t >= 3600) snprintf(out, outlen, "%d:%02d:%02d", t / 3600, (t / 60) % 60, t % 60);
    else snprintf(out, outlen, "%02d:%02d", t / 60, t % 60);
}

void toast(bool error, const char *fmt, const char *arg) {
    snprintf(A.toast, sizeof(A.toast), fmt, arg ? arg : "");
    A.toast_until = GetTime() + (error ? 5.0 : 3.5);
    A.toast_error = error;
}

// Ellipsize from the start so the informative tail of a path stays visible
static void ellipsize_start(UIFont f, const char *s, float max_w, char *out, int outlen) {
    snprintf(out, outlen, "%s", s);
    if (ui_measure(f, out).x <= max_w) return;
    for (const char *p = s; *p; p++) {
        if (((unsigned char)*p & 0xC0) == 0x80) continue;
        snprintf(out, outlen, "...%s", p);
        if (ui_measure(f, out).x <= max_w) return;
    }
}

/* ================================================================ settings */

void app_config_file(char *out, int outlen, const char *name) {
    char dir[PATH_LEN];
    plat_config_dir(dir, sizeof(dir));
    snprintf(out, outlen, "%s/%s", dir, name);
}

void app_save_settings(void) {
    char dir[PATH_LEN], path[PATH_LEN], parent[PATH_LEN];
    plat_config_dir(dir, sizeof(dir));
    snprintf(parent, sizeof(parent), "%s", dir);
    char *slash = strrchr(parent, '/');
    if (slash) {
        *slash = '\0';
        mkdir(parent, 0755);
    }
    mkdir(dir, 0755);
    app_config_file(path, sizeof(path), "gui.conf");
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "# eLecTra GUI settings\n");
    fprintf(f, "library=%s\ncourse=%s\nslides=%s\noutput=%s\nelectra=%s\n", A.library, A.course, A.slides, A.output, A.electra);
    fprintf(f, "force=%d\nforce_latex=%d\nskip_latex=%d\nsequential=%d\ndenoise=%d\nsidebar=%d\nvideo_speed=%g\nvoice=%d\n",
            A.opt_force, A.opt_force_latex, A.opt_skip_latex, A.opt_sequential, A.opt_denoise, A.sidebar_open, A.video_speed, A.voice);
    fprintf(f, "zoom_enhance=%d\nzoom_split=%.3f\npane_split=%.3f\n", A.zoom_enhance, A.zoom_split, A.pane_split);
    if (A.last_zoom.width > 0)
        fprintf(f, "zoom_region=%.5f,%.5f,%.5f,%.5f\n", A.last_zoom.x, A.last_zoom.y, A.last_zoom.width, A.last_zoom.height);
    fclose(f);
}

static void load_settings(void) {
    snprintf(A.electra, sizeof(A.electra), "electra");
    A.sidebar_open = true;
    A.video_speed = 1;
    A.zoom_split = ZOOM_SPLIT;
    A.pane_split = PANE_SPLIT;
    char path[PATH_LEN], line[PATH_LEN + 64];
    app_config_file(path, sizeof(path), "gui.conf");
    FILE *f = fopen(path, "r");
    if (f) {
        while (fgets(line, sizeof(line), f)) {
            line[strcspn(line, "\r\n")] = '\0';
            char *eq = strchr(line, '=');
            if (line[0] == '#' || !eq) continue;
            *eq = '\0';
            const char *k = line, *v = eq + 1;
            if (!strcmp(k, "library")) snprintf(A.library, sizeof(A.library), "%s", v);
            else if (!strcmp(k, "course")) snprintf(A.course, sizeof(A.course), "%s", v);
            else if (!strcmp(k, "slides")) snprintf(A.slides, sizeof(A.slides), "%s", v);
            else if (!strcmp(k, "output")) snprintf(A.output, sizeof(A.output), "%s", v);
            else if (!strcmp(k, "electra") && v[0]) snprintf(A.electra, sizeof(A.electra), "%s", v);
            else if (!strcmp(k, "force")) A.opt_force = atoi(v);
            else if (!strcmp(k, "force_latex")) A.opt_force_latex = atoi(v);
            else if (!strcmp(k, "skip_latex")) A.opt_skip_latex = atoi(v);
            else if (!strcmp(k, "sequential")) A.opt_sequential = atoi(v);
            else if (!strcmp(k, "sidebar")) A.sidebar_open = atoi(v);
            else if (!strcmp(k, "denoise")) A.opt_denoise = atoi(v);
            else if (!strcmp(k, "video_speed") && atof(v) > 0) A.video_speed = atof(v);
            else if (!strcmp(k, "voice")) A.voice = atoi(v) & (VOICE_NOISE | VOICE_LEVEL | VOICE_CLARITY);
            else if (!strcmp(k, "zoom_enhance")) A.zoom_enhance = atoi(v) != 0;
            else if (!strcmp(k, "pane_split") && atof(v) > 0.05 && atof(v) < 0.95) A.pane_split = (float)atof(v);
            else if (!strcmp(k, "zoom_split")) A.zoom_split = clamp_split((float)atof(v));
            else if (!strcmp(k, "zoom_region")) {
                Rectangle z;
                if (sscanf(v, "%f,%f,%f,%f", &z.x, &z.y, &z.width, &z.height) == 4 && z.width > 0 && z.height > 0 &&
                    z.x >= 0 && z.y >= 0 && z.x + z.width <= 1.001f && z.y + z.height <= 1.001f)
                    A.last_zoom = z;
            }
        }
        fclose(f);
    }
    A.sidebar_w = A.sidebar_open ? SIDEBAR_W : 0;

    // the settings shared with electra (LLM, how course recordings and documents are read)
    app_config_file(path, sizeof(path), "config");
    config_load(&CFG, path);
    app_config_changed();
    // on-demand slides live in a temporary folder that is gone after a restart
    if (A.slides[0] && courses_is_temp(A.slides) && !DirectoryExists(A.slides)) A.slides[0] = '\0';
    // 1.0.0 could save notes there, where they went with it
    if (courses_is_temp(A.output)) {
        A.output[0] = '\0';
        if (A.course[0]) courses_notes_dir(A.course, A.output, sizeof(A.output));
    }
}

void app_config_path(char *out, int outlen) { app_config_file(out, outlen, "config"); }

void app_save_config(void) {
    char path[PATH_LEN], err[256] = "";
    app_config_path(path, sizeof(path));
    if (!config_save(&CFG, path, err, sizeof(err))) toast(true, "%s", err);
    app_config_changed();
}

void app_config_changed(void) {
    snprintf(A.llm, sizeof(A.llm), "%s", CFG.llm_cli[0] ? CFG.llm_cli : "not configured");
}

/* ================================================================ library */

static int cmp_lib(const void *a, const void *b) {
    return strcasecmp(((const LibEntry *)a)->name, ((const LibEntry *)b)->name);
}

void app_scan_library(void) {
    A.nlib = 0;
    if (!A.library[0]) return;
    DIR *dir = opendir(A.library);
    if (!dir) return;
    struct dirent *e;
    while ((e = readdir(dir)) && A.nlib < MAX_LIB) {
        if (e->d_name[0] == '.' || !ends_with_ci(e->d_name, ".pdf")) continue;
        LibEntry *l = &A.lib[A.nlib++];
        snprintf(l->path, sizeof(l->path), "%s/%s", A.library, e->d_name);
        snprintf(l->name, sizeof(l->name), "%s", e->d_name);
        l->name[strlen(l->name) - 4] = '\0';
    }
    closedir(dir);
    qsort(A.lib, A.nlib, sizeof(LibEntry), cmp_lib);
}

void app_set_library(const char *path) {
    make_abs(path, A.library, sizeof(A.library));
    A.lib_scroll = 0;
    app_scan_library();
    app_save_settings();
}

static bool in_library(const char *path) {
    for (int i = 0; i < A.nlib; i++) if (!strcmp(A.lib[i].path, path)) return true;
    return false;
}

/* ================================================================ clipboard */

static bool scripted;      // a --script run: copies stay inside the app (the user's clipboard is theirs)
static char *copied;       // what was copied last

void app_copy_text(const char *text) {
    free(copied);
    copied = strdup(text ? text : "");
    if (!scripted && copied) SetClipboardText(copied);
}

const char *app_copied_text(void) { return copied ? copied : ""; }

/* ================================================================ tabs */

static void remember_position(void);

Tab *app_active_tab(void) { return A.ntabs ? &A.tabs[A.active] : NULL; }

static int beside_index(void) {
    for (int i = 0; i < A.ntabs; i++) if (A.tabs[i].beside) return i;
    return -1;
}

Tab *app_beside_tab(void) {
    int i = beside_index();
    return i >= 0 && i != A.active ? &A.tabs[i] : NULL;
}

void app_close_beside(void) {
    for (int i = 0; i < A.ntabs; i++) A.tabs[i].beside = A.tabs[i].front = false;
}

// Tabs are chosen, moved and closed all over the app by their index in A.active; this makes sense of it
// for the two sides. Choosing the tab beside swaps the two roles, and each stays on its side. When
// the active one was closed, the other is shown alone.
static void settle_panes(void) {
    int c = beside_index(), front = -1;
    if (c < 0) return;
    for (int i = 0; i < A.ntabs; i++) if (A.tabs[i].front) front = i;
    if (front < 0) {
        A.active = c;
        app_close_beside();
        return;
    }
    if (A.active == c) {
        A.tabs[c].beside = false;
        A.tabs[front].beside = true;
        A.beside_left = !A.beside_left;
        c = front;
    }
    if (A.tabs[c].kind == TAB_COURSE && A.tabs[A.active].kind == TAB_COURSE) {   // one course page is open at a time
        app_close_beside();
        return;
    }
    for (int i = 0; i < A.ntabs; i++) A.tabs[i].front = i == A.active;
}

void app_open_beside(int i, bool left) {
    if (i < 0 || i >= A.ntabs || A.ntabs < 2) return;
    int other = i;
    if (i == A.active) {   // the one shown goes to that side, next to the one beside it or its neighbor
        other = beside_index();
        if (other < 0 || other == i) other = i > 0 ? i - 1 : i + 1;
        left = !left;
    }
    if (A.tabs[other].kind == TAB_COURSE && A.tabs[A.active].kind == TAB_COURSE) {
        toast(true, "Two course pages cannot be shown side by side", NULL);
        return;
    }
    app_close_beside();
    A.tabs[other].beside = true;
    A.tabs[A.active].front = true;
    A.beside_left = left;
}

// The keyboard goes to the other side
static void focus_other_pane(void) {
    int c = beside_index();
    if (c < 0 || c == A.active) return;
    A.active = c;
    settle_panes();
}

const char *app_tab_title(const Tab *t) {
    return t->kind == TAB_PDF ? pdf_title(t->pdf) : t->kind == TAB_VIDEO ? video_title(t->video)
         : t->kind == TAB_COURSE ? t->course->name : t->pending->title;
}
const char *app_tab_path(const Tab *t) {
    return t->kind == TAB_PDF ? pdf_path(t->pdf) : t->kind == TAB_VIDEO ? video_path(t->video)
         : t->kind == TAB_COURSE ? t->course->path : t->pending->path;
}

/* ---- groups of tabs */

int app_space_tabs(int k) { return k == A.space ? A.ntabs : A.spaces[k].ntabs; }

void app_swap_space(int k) {
    if (k == A.space || k < 0 || k >= A.nspaces) return;
    Space *from = &A.spaces[A.space], *to = &A.spaces[k];
    memcpy(from->tabs, A.tabs, sizeof(A.tabs));
    from->ntabs = A.ntabs;
    from->active = A.active;
    from->beside_left = A.beside_left;
    memcpy(A.tabs, to->tabs, sizeof(A.tabs));
    A.ntabs = to->ntabs;
    A.active = to->active;
    A.beside_left = to->beside_left;
    A.space = k;
}

int app_make_space(int id, const char *name) {
    for (int k = 0; k < A.nspaces; k++) if (A.spaces[k].id == id) return k;
    if (A.nspaces == MAX_SPACES) return -1;
    Space *s = &A.spaces[A.nspaces];
    memset(s, 0, sizeof(*s));
    s->id = id;
    snprintf(s->name, sizeof(s->name), "%s", name);
    return A.nspaces++;
}

static void drop_space(int k) {   // an empty one, not shown
    memmove(&A.spaces[k], &A.spaces[k + 1], sizeof(Space) * (size_t)(A.nspaces - k - 1));
    A.nspaces--;
    if (A.space > k) A.space--;
}

static void save_stream_position(Video *v);

void app_enter_space(int k) {
    if (k == A.space || k < 0 || k >= A.nspaces) return;
    for (int i = 0; i < A.ntabs; i++) {   // nothing plays, nor uses the graphics memory, out of sight
        Tab *t = &A.tabs[i];
        t->held = t->dragged = false;
        t->slide = 0;
        if (t->kind == TAB_PDF) pdf_release(t->pdf);
        if (t->kind != TAB_VIDEO) continue;
        save_stream_position(t->video);
        video_pause(t->video);
    }
    A.speed_menu = A.voice_menu = A.find_open = false;
    app_swap_space(k);
    for (int i = 0; i < A.ntabs; i++) if (A.tabs[i].kind == TAB_VIDEO) video_set_voice(A.tabs[i].video, A.voice);
    if (!A.sidebar_open) toast(false, "Tabs of %s", k ? A.spaces[k].name : "the library");   // the sidebar tells otherwise
}

// Every frame: a course whose last tab was closed has no group any more
static void tidy_spaces(void) {
    for (int k = A.nspaces - 1; k > 0; k--) if (k != A.space && !A.spaces[k].ntabs) drop_space(k);
    if (!A.space || A.ntabs) return;
    int gone = A.space;
    bool looking = A.view == VIEW_LIBRARY;
    app_swap_space(0);
    drop_space(gone);
    if (looking) A.view = VIEW_COURSES;   // where another one is chosen
}

void app_close_space(int k) {
    if (k <= 0 || k >= A.nspaces) return;
    int was = A.space;
    app_swap_space(k);
    while (A.ntabs) app_close_tab(A.ntabs - 1);
    if (was != k) app_swap_space(was);
    tidy_spaces();
}

void app_close_file(const char *path) {
    int was = A.space;
    for (int k = 0; k < A.nspaces; k++) {
        app_swap_space(k);
        for (int i = A.ntabs - 1; i >= 0; i--)
            if (A.tabs[i].kind == TAB_VIDEO && !strcmp(video_path(A.tabs[i].video), path)) app_close_tab(i);
    }
    app_swap_space(was);
}

bool app_open_for(const char *course, const char *path, int page, double seconds) {
    remember_position();
    for (int k = 1; course[0] && k < A.nspaces; k++) if (!strcmp(A.spaces[k].name, course)) app_enter_space(k);
    return app_open(path, page, seconds, false);
}

static const char *VIEW_PATHS[] = { NULL, "view:new", "view:courses", "view:settings" };   // by VIEW_*

// Where the user is now, for the history: the active tab (a PDF's scroll, a video's time), or a view
// other than the library ("view:courses")
static bool current_place(HistEntry *h) {
    Tab *t = A.view == VIEW_LIBRARY ? app_active_tab() : NULL;
    if (A.view != VIEW_LIBRARY) snprintf(h->path, PATH_LEN, "%s", VIEW_PATHS[A.view]);
    else if (t && app_tab_path(t)[0]) snprintf(h->path, PATH_LEN, "%s", app_tab_path(t));
    else return false;
    h->scroll = t && t->kind == TAB_PDF ? pdf_scroll(t->pdf) : 0;
    h->time = t && t->kind == TAB_VIDEO ? video_time(t->video) : -1;
    h->space = A.spaces[A.space].id;
    return true;
}

// The same place: same document or view, and for a PDF about the same scroll
static bool same_place(const HistEntry *a, const HistEntry *b) {
    return !strcmp(a->path, b->path) && (a->space == b->space || !strncmp(a->path, "view:", 5)) && fabsf(a->scroll - b->scroll) < 50;
}

// Before going somewhere else: where the user was goes on the history (Back returns there). The
// same place twice in a row is kept once, at its latest position.
static void remember_position(void) {
    HistEntry now;
    if (!current_place(&now)) return;
    if (A.nhist && same_place(&A.hist[A.nhist - 1], &now)) {
        A.hist[A.nhist - 1] = now;
        return;
    }
    if (A.nhist == MAX_HIST) {
        memmove(&A.hist[0], &A.hist[1], sizeof(HistEntry) * (MAX_HIST - 1));
        A.nhist--;
    }
    A.hist[A.nhist++] = now;
}

static void push_history_at(const char *path, float scroll) {
    if (A.nhist == MAX_HIST) {
        memmove(&A.hist[0], &A.hist[1], sizeof(HistEntry) * (MAX_HIST - 1));
        A.nhist--;
    }
    HistEntry *h = &A.hist[A.nhist++];
    snprintf(h->path, PATH_LEN, "%s", path);
    h->scroll = scroll;
    h->time = -1;
    h->space = A.spaces[A.space].id;
}

static int find_tab(const char *path) {
    for (int i = 0; i < A.ntabs; i++) if (!strcmp(app_tab_path(&A.tabs[i]), path)) return i;
    return -1;
}

// Adds a tab after the active one and returns its index
static int insert_tab(Tab t) {
    int i = A.ntabs ? A.active + 1 : 0;
    memmove(&A.tabs[i + 1], &A.tabs[i], sizeof(Tab) * (A.ntabs - i));
    A.tabs[i] = t;
    A.ntabs++;
    return i;
}

static void save_stream_position(Video *v) {
    if (courses_is_stream(video_path(v)) && video_duration(v) > 0) courses_save_position(video_path(v), video_time(v), video_duration(v));
}

// A course recording finished opening (or reopened with a fresh link after its old one broke)
static void place_stream(StreamReady *s, bool in_sight) {
    int j = -1;   // the tab waiting for it
    for (int k = 0; k < A.ntabs; k++)
        if (A.tabs[k].kind == TAB_LOADING && !A.tabs[k].pending->failed && !strcmp(A.tabs[k].pending->key, s->key)) j = k;
    if (!s->replace && j >= 0) {
        int other = -1;   // already playing in another tab: that one stays
        for (int k = 0; k < A.ntabs; k++)
            if (A.tabs[k].kind == TAB_VIDEO && !strcmp(video_path(A.tabs[k].video), s->path)) other = k;
        bool active = A.active == j, paused = A.tabs[j].pending->paused;
        if (other >= 0) {
            vdec_close(s->dec);
            app_close_tab(j);
            if (active) A.active = other > j ? other - 1 : other;
            return;
        }
        Pending *p = A.tabs[j].pending;
        A.tabs[j] = (Tab){ .kind = TAB_VIDEO, .video = video_wrap(s->dec, s->path, s->title), .zoom = p->zoom, .zoom_on = p->zoom_on,
                            .beside = A.tabs[j].beside, .front = A.tabs[j].front };
        free(p);
        Video *v = A.tabs[j].video;
        video_set_speed(v, A.video_speed);
        video_set_voice(v, A.voice);
        if (s->seconds > 0) video_seek(v, s->seconds);
        if (active && !paused && in_sight) {   // plays when it is in front, waits when another tab was chosen meanwhile
            video_play(v);
            A.last_activity = GetTime();
        }
        return;
    }
    int i = find_tab(s->path);
    if (s->replace) {
        if (i >= 0 && A.tabs[i].kind == TAB_VIDEO) video_replace_decoder(A.tabs[i].video, s->dec, video_time(A.tabs[i].video));
        else vdec_close(s->dec);
        return;
    }
    if (i < 0 && A.ntabs == MAX_TABS) {
        toast(true, "Too many open tabs; close one first", NULL);
        vdec_close(s->dec);
        return;
    }
    if (i >= 0) {   // opened twice: keep the tab, drop the new connection
        vdec_close(s->dec);
    } else {
        Tab t = { .kind = TAB_VIDEO, .video = video_wrap(s->dec, s->path, s->title) };
        video_set_speed(t.video, A.video_speed);
        video_set_voice(t.video, A.voice);
        i = insert_tab(t);
    }
    A.active = i;
    A.view = VIEW_LIBRARY;
    Video *v = A.tabs[i].video;
    if (s->seconds > 0) video_seek(v, s->seconds);
    video_play(v);
    A.last_activity = GetTime();
}

static void add_stream(StreamReady *s) {
    int was = A.space, home = -1;
    for (int n = 0; n < A.nspaces && home < 0; n++) {
        int k = (was + n) % A.nspaces;   // the group shown first
        const Tab *tabs = k == was ? A.tabs : A.spaces[k].tabs;
        for (int i = 0; i < app_space_tabs(k); i++) {
            const Tab *t = &tabs[i];
            if (s->replace ? t->kind == TAB_VIDEO && !strcmp(video_path(t->video), s->path) && video_failed(t->video)
                           : t->kind == TAB_LOADING && !t->pending->failed && !strcmp(t->pending->key, s->key)) home = k;
        }
    }
    if (home >= 0) app_swap_space(home);
    place_stream(s, home < 0 || home == was);
    app_swap_space(was);
}

// The index in CO.courses of the course with this id, -1 if it is not in the list
static int course_index(int id) {
    for (int i = 0; i < CO.ncourses; i++) if (CO.courses[i].id == id) return i;
    return -1;
}

static void open_course(int i, bool remember) {
    if (i < 0 || i >= CO.ncourses) return;
    char path[32];
    snprintf(path, sizeof(path), "course:%d", CO.courses[i].id);
    int group = app_make_space(CO.courses[i].id, CO.courses[i].name);
    if (group < 0) {
        toast(true, "Too many open courses; close one first", NULL);
        return;
    }
    if (group != A.space) {
        if (remember) remember_position();
        remember = false;   // the place left is in the other group
        app_enter_space(group);
        A.view = VIEW_LIBRARY;
    }
    int k = find_tab(path);
    if (k < 0) {
        if (A.ntabs == MAX_TABS) {
            toast(true, "Too many open tabs; close one first", NULL);
            return;
        }
        CourseTab *c = calloc(1, sizeof(*c));
        if (!c) return;
        c->id = CO.courses[i].id;
        snprintf(c->path, sizeof(c->path), "%s", path);
        snprintf(c->name, sizeof(c->name), "%s", CO.courses[i].name);
        if (remember) remember_position();
        memmove(&A.tabs[1], &A.tabs[0], sizeof(Tab) * (size_t)A.ntabs++);   // the first of its group
        A.tabs[k = 0] = (Tab){ .kind = TAB_COURSE, .course = c };
    } else if (remember && (k != A.active || A.view != VIEW_LIBRARY)) {
        remember_position();
    }
    A.active = k;
    A.view = VIEW_LIBRARY;
    A.tabs[k].course->quiet = false;
    courses_open(i, true);   // shown as saved when it was read moments ago
}

void app_open_course(int i) { open_course(i, true); }

// A PDF written again while it is open (notes made anew, a document built again) is shown as it is now
static void refresh_pdf(Tab *t) {
    if (t->kind != TAB_PDF || !pdf_outdated(t->pdf)) return;
    PdfDoc *fresh = pdf_reload(t->pdf);
    if (!fresh) return;
    t->pdf = fresh;
    toast(false, "%s has changed: showing the new version", pdf_title(fresh));
}

static void refresh_pdfs(void) {
    static double at;
    if (GetTime() - at < 1 || IsMouseButtonDown(MOUSE_BUTTON_LEFT)) return;
    at = GetTime();
    for (int i = 0; i < A.ntabs; i++) refresh_pdf(&A.tabs[i]);
}

// Opens path (PDF or video) in a tab, jumping to page / seeking to seconds when >= 0
bool app_open(const char *path, int page, double seconds, bool remember) {
    if (remember) remember_position();
    if (!strncmp(path, "course:", 7)) {   // a course's page
        int i = course_index(atoi(path + 7));
        if (i < 0) {
            toast(true, "That course is not in your course list any more", NULL);
            return false;
        }
        open_course(i, false);   // remembered above, if it is to be
        return true;
    }
    bool is_video = is_video_file(path);

    int i = find_tab(path);
    if (i < 0 && courses_is_stream(path)) {   // a recording: a new link comes from Webex first
        courses_reopen(path, seconds >= 0 ? seconds : courses_position(path, NULL));
        return true;
    }
    A.view = VIEW_LIBRARY;
    if (i < 0) {
        if (A.ntabs == MAX_TABS) {
            toast(true, "Too many open tabs; close one first", NULL);
            return false;
        }
        char err[512];
        Tab t = { .kind = is_video ? TAB_VIDEO : TAB_PDF };
        if (is_video && (t.video = video_open(path, err, sizeof(err)))) {
            video_set_speed(t.video, A.video_speed);
            video_set_voice(t.video, A.voice);
        }
        else t.pdf = pdf_open(path, err, sizeof(err));
        if (!t.video && !t.pdf) {
            char msg[1024];
            snprintf(msg, sizeof(msg), "Cannot open %s: %s", base_name(path), err);
            toast(true, "%s", msg);
            if (remember && A.nhist) A.nhist--;
            return false;
        }
        i = insert_tab(t);
    }
    A.active = i;
    Tab *t = &A.tabs[i];
    refresh_pdf(t);
    if (t->kind == TAB_PDF && page >= 0) pdf_goto_page(t->pdf, page);
    if (t->kind == TAB_VIDEO) {
        if (seconds >= 0) video_seek(t->video, seconds);
        if (seconds >= 0 || !video_playing(t->video)) video_play(t->video);
        A.last_activity = GetTime();
    }
    return true;
}

void app_close_tab(int i) {
    if (i < 0 || i >= A.ntabs) return;
    Tab *t = &A.tabs[i];
    if (t->kind == TAB_PDF) pdf_close(t->pdf);
    else if (t->kind == TAB_COURSE) free(t->course);
    else if (t->kind == TAB_LOADING) {   // closing it stops the opening
        if (!t->pending->failed && !strcmp(CO.opening, t->pending->key)) courses_cancel_play();
        free(t->pending);
    } else {
        if (PG.boost == t->video) PG.boost = NULL;
        courses_cancel_reconnect(video_path(t->video));
        save_stream_position(t->video);
        video_close(t->video);
    }
    memmove(&A.tabs[i], &A.tabs[i + 1], sizeof(Tab) * (A.ntabs - i - 1));
    A.ntabs--;
    if (A.active >= A.ntabs) A.active = A.ntabs - 1;
    if (A.active < 0) A.active = 0;
}

// Back: to the last place on the history. A place where the user already is, or one that cannot be
// opened any more (a deleted file), is skipped. A video goes back to its time (a closed recording
// reopens there); a PDF to its scroll.
void app_go_back(void) {
    HistEntry now;
    bool here = current_place(&now);
    while (A.nhist > 0) {
        HistEntry h = A.hist[--A.nhist];
        if (here && same_place(&h, &now) && h.time < 0) continue;
        if (!strncmp(h.path, "view:", 5)) {
            for (int v = 1; v < 4; v++) if (!strcmp(h.path, VIEW_PATHS[v])) A.view = v;
            return;
        }
        int was = A.space, group = 0;   // to the group it was in, opened again if it was closed
        if (h.space) {
            int c = course_index(h.space);
            for (int k = 1; k < A.nspaces; k++) if (A.spaces[k].id == h.space) group = k;
            if (!group && c >= 0) group = app_make_space(h.space, CO.courses[c].name);
        }
        app_enter_space(group < 0 ? 0 : group);
        bool reopening = courses_is_stream(h.path) && find_tab(h.path) < 0;
        if (reopening) A.back_opening = true;   // its loading tab is no new place on the history
        if (!app_open(h.path, -1, h.time, false)) {
            A.back_opening = false;
            app_enter_space(was);
            continue;
        }
        Tab *t = app_active_tab();
        if (t && t->kind == TAB_PDF && !strcmp(pdf_path(t->pdf), h.path)) pdf_set_scroll(t->pdf, h.scroll);
        return;
    }
}

static void set_active(int i) {
    if (i == A.active || i < 0 || i >= A.ntabs) return;
    remember_position();
    A.active = i;
}

void app_set_active(int i) {
    set_active(i);
    A.view = VIEW_LIBRARY;
}

void app_set_sidebar(bool open) {
    A.sidebar_open = open;
    app_save_settings();
}

/* ================================================================ links */

// A link target's file name as people read it: a web address's last part, without its query and
// with %20 and the like decoded
static void link_file_name(const char *path, char *out, int outlen) {
    if (strncmp(path, "http", 4) != 0) {
        snprintf(out, outlen, "%s", base_name(path));
        return;
    }
    char last[1024];
    snprintf(last, sizeof(last), "%s", base_name(path));
    last[strcspn(last, "?#")] = '\0';
    int k = 0;
    for (const char *p = last; *p && k < outlen - 1; p++) {
        if (p[0] == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
            char hex[3] = { p[1], p[2], 0 };
            out[k++] = (char)strtol(hex, NULL, 16);
            p += 2;
        } else {
            out[k++] = *p;
        }
    }
    out[k] = '\0';
}

void app_describe_link(const char *uri, const char *doc_path, char *out, int outlen) {
    LinkTarget t;
    char when[32];
    parse_link(uri, doc_path, &t);
    switch (t.kind) {
    case LK_VIDEO:
        fmt_clock(t.seconds, when, sizeof(when));
        snprintf(out, outlen, "Play recording from %s", when);
        break;
    case LK_PDF: {
        char name[512];
        link_file_name(t.path, name, sizeof(name));
        if (t.page >= 0) snprintf(out, outlen, "Open slide %d of %s", t.page + 1, name);
        else snprintf(out, outlen, "Open %s", name);
        break;
    }
    default:
        snprintf(out, outlen, "%s", uri);
    }
}

// What a note links to is not on this Mac: from Webex or WeBeep, at the same minute or page
static void open_remote(const LinkTarget *t) {
    const char *name = base_name(t->path);
    RemoteFile r;
    if (!courses_find_remote(t->path, A.space ? A.spaces[A.space].name : "", &r)) {
        toast(true, CO.signed_in ? "%s is not on this Mac, nor in the course pages opened so far" : "%s is not on this Mac. Sign in to your courses to open it from there", name);
        return;
    }
    if (r.kind == REMOTE_FILE) {
        courses_open_document(r.url, t->page, t->kind == LK_VIDEO ? t->seconds : -1);
        toast(false, "%s is not on this Mac: opening it from WeBeep", name);
        return;
    }
    if (r.kind == REMOTE_STREAM) app_open(r.url, -1, t->seconds, true);
    else courses_play_at(&r, t->seconds);
    toast(false, "%s is not on this Mac: playing it from Webex", name);
}

void app_follow_link(const char *uri, const char *doc_path) {
    LinkTarget t;
    parse_link(uri, doc_path, &t);
    if ((t.kind == LK_VIDEO || t.kind == LK_PDF) && A.view == VIEW_LIBRARY) focus_other_pane();   // the notes stay in sight
    switch (t.kind) {
    case LK_VIDEO:
        if (courses_is_stream(t.path)) app_open(t.path, -1, t.seconds, true);   // a recording on Webex
        else if (access(t.path, R_OK) == 0) app_open(t.path, -1, t.seconds, true);
        else open_remote(&t);
        break;
    case LK_PDF:
        if (!strncmp(t.path, "http", 4)) {   // a course document on WeBeep: fetched with the sign-in
            courses_open_document(t.path, t.page, -1);
            char name[512];
            link_file_name(t.path, name, sizeof(name));
            toast(false, "Opening %s from WeBeep", name);
        } else if (access(t.path, R_OK) != 0) open_remote(&t);
        else app_open(t.path, t.page, -1, true);
        break;
    default:
        plat_open(t.path);
    }
}

/* ================================================================ jobs */

static char job_videos[RUN_MAX_VIDEOS][PATH_LEN];
static char job_out[PATH_LEN], job_slides[PATH_LEN];

bool app_is_notes(const char *path) { return ends_with_ci(path, ".tex"); }

bool app_notes_tex(const char *pdf, char *out, size_t outlen) {   // <dir>/<name>.pdf -> <dir>/generated/<name>/<name>.tex
    const char *slash = strrchr(pdf, '/');
    if (!slash || !ends_with_ci(pdf, ".pdf")) return false;
    int name = (int)strlen(slash + 1) - 4;
    snprintf(out, outlen, "%.*s/generated/%.*s/%.*s.tex", (int)(slash - pdf), pdf, name, slash + 1, name, slash + 1);
    return FileExists(out);
}

void app_doc_base(char *out, size_t outlen) {   // as course_book.py names it
    const char *s = A.doc_name + strspn(A.doc_name, " .");
    snprintf(out, outlen, "%s", s);
    for (char *p = out; *p; p++) if (strchr("/:\\", *p)) *p = '-';
    for (size_t n = strlen(out); n > 0 && strchr(" .", out[n - 1]);) out[--n] = '\0';
}

bool app_doc_outline(char *out, size_t outlen) {
    char base[sizeof(A.doc_name)], dir[PATH_LEN];
    app_doc_base(base, sizeof(base));
    if (!base[0] || !A.output[0]) return false;
    make_abs(A.output, dir, sizeof(dir));
    char pdf[PATH_LEN + 256], copy[PATH_LEN + 512];
    snprintf(pdf, sizeof(pdf), "%s/%s.pdf", dir, base);
    snprintf(copy, sizeof(copy), "%s/generated/books/%s/%s.pdf", dir, base, base);
    snprintf(out, outlen, "%s/generated/books/%s/outline.txt", dir, base);
    return FileExists(out) && (FileExists(pdf) || !FileExists(copy));   // deleted by the user: a new one, as course_book.py does
}

#define MAX_ARGS (2 * RUN_MAX_VIDEOS + 20)

// Builds electra's argument list from the form; returns the count
static int build_args(const char **args) {
    int n = 0;
    make_abs(A.output, job_out, sizeof(job_out));
    args[n++] = "-o";
    args[n++] = job_out;
    args[n++] = "-c";
    args[n++] = A.course;
    if (A.slides[0]) {
        make_abs(A.slides, job_slides, sizeof(job_slides));
        args[n++] = "-s";
        args[n++] = job_slides;
    }
    if (A.opt_force) args[n++] = "-f";
    if (A.opt_force_latex) args[n++] = "-fl";
    if (A.opt_skip_latex) args[n++] = "--skip-latex";
    if (A.opt_sequential) args[n++] = "--sequential";
    if (A.opt_denoise) args[n++] = "--denoise";
    for (int i = 0; i < A.nvideos; i++) make_abs(A.videos[i], job_videos[i], PATH_LEN);
    static char doc[sizeof(A.doc_name)];
    app_doc_base(doc, sizeof(doc));
    if (A.opt_document && doc[0]) {
        args[n++] = "--document";
        args[n++] = doc;
    }
    if ((A.opt_document && doc[0]) || A.opt_force_latex) {
        for (int i = 0; i < A.nvideos; i++) {
            if (!app_is_notes(job_videos[i])) continue;
            args[n++] = "--notes";
            args[n++] = job_videos[i];
        }
    }
    args[n++] = "--";
    for (int i = 0; i < A.nvideos; i++) if (!app_is_notes(job_videos[i])) args[n++] = job_videos[i];
    return n;
}

static void append_quoted(char *out, size_t outlen, const char *s) {
    bool plain = s[0] != '\0';
    for (const char *p = s; *p; p++) {
        if (!isalnum((unsigned char)*p) && !strchr("-_./=:+,@%", *p)) plain = false;
    }
    size_t len = strlen(out);
    if (plain) {
        snprintf(out + len, outlen - len, " %s", s);
        return;
    }
    snprintf(out + len, outlen - len, " '");
    for (const char *p = s; *p; p++) {
        len = strlen(out);
        if (*p == '\'') snprintf(out + len, outlen - len, "'\\''");
        else snprintf(out + len, outlen - len, "%c", *p);
    }
    len = strlen(out);
    snprintf(out + len, outlen - len, "'");
}

void app_command_preview(char *out, size_t outlen) {
    const char *args[MAX_ARGS];
    int n = build_args(args);
    snprintf(out, outlen, "%s", A.electra);
    for (int i = 0; i < n; i++) append_quoted(out, outlen, args[i]);
}

bool app_start_job(void) {
    A.form_error[0] = '\0';
    trim(A.course);
    char doc[sizeof(A.doc_name)] = "", outline[PATH_LEN + 256];
    if (A.opt_document) app_doc_base(doc, sizeof(doc));
    int notes = 0;
    bool same_name = false;   // the document's PDF would take a lecture's place
    for (int i = 0; i < A.nvideos; i++) {
        const char *b = base_name(A.videos[i]), *dot = strrchr(b, '.');
        notes += app_is_notes(A.videos[i]);
        same_name |= doc[0] && strlen(doc) == (dot ? (size_t)(dot - b) : strlen(b)) && !strncmp(b, doc, strlen(doc));
    }
    A.start_waiting = false;
    if (A.run.running) snprintf(A.form_error, sizeof(A.form_error), "A transcription is already running.");
    else if (!A.course[0]) snprintf(A.form_error, sizeof(A.form_error), "Enter the course name.");
    else if (A.opt_document && !doc[0]) snprintf(A.form_error, sizeof(A.form_error), "Give the document a name.");
    else if (same_name) snprintf(A.form_error, sizeof(A.form_error), "A lecture has the document's name: choose another one.");
    else if (A.opt_document && A.opt_skip_latex) snprintf(A.form_error, sizeof(A.form_error), "One document needs the notes: turn off Skip LaTeX.");
    else if (A.nvideos == 0 && !(A.opt_document && app_doc_outline(outline, sizeof(outline))))
        snprintf(A.form_error, sizeof(A.form_error), "Add at least one lecture video.");
    else if (notes && !A.opt_document && !A.opt_force_latex)
        snprintf(A.form_error, sizeof(A.form_error), "Notes are there: choose One document, or Rebuild LaTeX only.");
    else if (!A.output[0]) snprintf(A.form_error, sizeof(A.form_error), "Choose an output folder.");
    else if (!A.opt_skip_latex && setup_bundled()[0] && !CFG.llm_cli[0]) snprintf(A.form_error, sizeof(A.form_error), "Choose the notes writer in Settings.");
    else if (setup_electra(A.electra) != A.electra && setup_state() != SETUP_READY && setup_state() != SETUP_NONE)
        snprintf(A.form_error, sizeof(A.form_error), "Download LaTeX and the speech model first (above).");
    if (A.form_error[0]) return false;

    const char *args[MAX_ARGS];
    int n = build_args(args);
    const char *vids[RUN_MAX_VIDEOS];
    for (int i = 0; i < A.nvideos; i++) vids[i] = job_videos[i];
    char err[512];
    if (!runner_start(&A.run, setup_electra(A.electra), args, n, vids, A.nvideos, job_out, err, sizeof(err))) {
        snprintf(A.form_error, sizeof(A.form_error), "%s", err);
        return false;
    }
    if (doc[0]) runner_add_document(&A.run, doc);
    snprintf(A.run_course, sizeof(A.run_course), "%s", A.course);
    for (int i = 0; i < A.run.nvideos; i++) {   // notes there are, but to write again
        RunVideo *v = &A.run.videos[i];
        if (!app_is_notes(v->video) || !(A.opt_force || A.opt_force_latex)) continue;
        v->status = RV_PENDING;
        v->stage = 0;
        snprintf(v->label, sizeof(v->label), "Waiting");
    }
    A.log_follow = true;
    A.cards_scroll = 0;
    app_save_settings();
    return true;
}

// Start: at once, or when the recordings on their way have arrived
static void request_start(void) {
    if (!courses_transcribe_pending()) {
        app_start_job();
        return;
    }
    A.form_error[0] = '\0';
    A.start_waiting = true;
    A.handed = A.expected = 0;
}

static void poll_start(void) {
    if (!A.start_waiting) return;
    int pending = courses_transcribe_pending();
    if (A.handed + pending > A.expected) A.expected = A.handed + pending;
    if (pending || A.run.running) return;
    A.start_waiting = false;
    if (!A.expected) return;   // they were all stopped
    if (A.handed >= A.expected) app_start_job();
    else snprintf(A.form_error, sizeof(A.form_error), "%d of the recordings did not arrive. Start goes on without.", A.expected - A.handed);
}

static void drop_video(int i) {
    memmove(A.videos[i], A.videos[i + 1], (size_t)(A.nvideos - i - 1) * PATH_LEN);
    A.nvideos--;
}

static void on_job_finished(void) {
    // the notes of each recording are remembered (the Courses view links them)
    int made = 0;
    const RunVideo *doc = NULL;
    for (int i = 0; i < A.run.nvideos; i++) {
        const RunVideo *rv = &A.run.videos[i];
        if (rv->document) doc = rv;
        char pdf[PATH_LEN + 520];
        snprintf(pdf, sizeof(pdf), "%s/%s.pdf", A.run.out_dir, rv->base);
        if (rv->document || app_is_notes(rv->video) || rv->status != RV_DONE || !FileExists(pdf)) continue;
        courses_note_made(rv->video, pdf);
        made++;
    }
    bool doc_made = doc && doc->status == RV_DONE;
    // the sound read from a stream is not kept once its notes are written. While the document is
    // still to be made, the notes take its place in the form
    for (int i = 0; i < A.run.nvideos; i++) {
        const RunVideo *rv = &A.run.videos[i];
        if (rv->document || rv->status != RV_DONE) continue;
        bool temp = courses_is_temp(rv->video), notes = app_is_notes(rv->video);
        if (temp) courses_forget_temp(rv->video);
        for (int k = 0; k < A.nvideos; k++) {
            if (strcmp(A.videos[k], rv->video) != 0) continue;
            char pdf[PATH_LEN + 520], tex[2 * PATH_LEN];
            snprintf(pdf, sizeof(pdf), "%s/%s.pdf", A.run.out_dir, rv->base);
            if (temp && doc && !doc_made && app_notes_tex(pdf, tex, sizeof(tex)) && strlen(tex) < PATH_LEN) strcpy(A.videos[k], tex);
            else if (temp || (notes && (doc_made || !doc))) drop_video(k);
            break;
        }
    }
    if (doc_made) {
        char pdf[PATH_LEN + 520];
        snprintf(pdf, sizeof(pdf), "%s/%s.pdf", A.run.out_dir, doc->base);
        courses_document_made(A.run_course, pdf);
        char base[sizeof(A.doc_name)];
        app_doc_base(base, sizeof(base));
        if (!strcmp(base, doc->base)) {   // the form is ready for something else
            A.opt_document = false;
            A.doc_name[0] = '\0';
        }
    }
    int failed = runner_count(&A.run, RV_FAILED);
    if (A.run.cancelled) toast(false, "Transcription cancelled", NULL);
    else if (doc_made && A.run.exit_code == 0) toast(false, "The document is ready: %s", doc->base);
    else if (doc_made) toast(true, "The document is ready, but lectures that failed are not in it", NULL);
    else if (A.run.exit_code == 0 && failed == 0 && made) {
        char where[PATH_LEN];
        const char *home = getenv("HOME");
        size_t hl = home ? strlen(home) : 0;
        if (hl && !strncmp(A.run.out_dir, home, hl) && A.run.out_dir[hl] == '/') snprintf(where, sizeof(where), "~%s", A.run.out_dir + hl);
        else snprintf(where, sizeof(where), "%s", A.run.out_dir);
        toast(false, "Transcription finished: the notes are in %s", where);
    }
    else if (A.run.exit_code == 0 && failed == 0) toast(false, "Transcription finished", NULL);
    else toast(true, "Transcription finished with errors (see log)", NULL);

    char lib[PATH_LEN];
    make_abs(A.library[0] ? A.library : A.run.out_dir, lib, sizeof(lib));
    if (!A.library[0]) app_set_library(A.run.out_dir);
    else if (!strcmp(lib, A.run.out_dir)) app_scan_library();
}

static bool dated(const char *name) {   // "2026-11-19 ..."
    for (int i = 0; i < 10; i++) if (i == 4 || i == 7 ? name[i] != '-' : !isdigit((unsigned char)name[i])) return false;
    return true;
}

void app_add_video(const char *path) {
    if (A.nvideos >= RUN_MAX_VIDEOS) return;
    char abs[PATH_LEN];
    make_abs(path, abs, sizeof(abs));
    char tex[2 * PATH_LEN];
    if (app_notes_tex(abs, tex, sizeof(tex)) && strlen(tex) < sizeof(abs)) strcpy(abs, tex);   // the PDF of a lecture's notes
    for (int i = 0; i < A.nvideos; i++) if (!strcmp(A.videos[i], abs)) return;
    // by date, when the names begin with it (as recordings' do): they are chosen from a list that has the
    // latest first, and arrive as their downloads end. The others stay as they were added
    int at = A.nvideos;
    if (dated(base_name(abs))) while (at > 0 && dated(base_name(A.videos[at - 1])) && strcmp(base_name(A.videos[at - 1]), base_name(abs)) > 0) at--;
    memmove(A.videos[at + 1], A.videos[at], (size_t)(A.nvideos - at) * PATH_LEN);
    snprintf(A.videos[at], PATH_LEN, "%s", abs);
    A.nvideos++;
}

void app_form_course(const char *course) {
    bool other = strcmp(A.course, course) != 0;
    if (other) {
        A.nvideos = 0;
        A.opt_document = false;
        A.doc_name[0] = '\0';
        A.slides[0] = '\0';
        snprintf(A.course, sizeof(A.course), "%s", course);
    }
    // an output folder chosen by hand stays for as long as the course does
    if (other || !A.output[0] || courses_is_temp(A.output)) courses_notes_dir(course, A.output, sizeof(A.output));
}

/* ================================================================ input events */

static void handle_dialog_result(void) {
    int tag;
    char out[16384];
    if (!plat_dialog_result(&tag, out, sizeof(out))) return;
    for (char *line = strtok(out, "\n"); line; line = strtok(NULL, "\n")) {
        trim(line);
        if (!line[0]) continue;
        strip_slash(line);
        switch (tag) {
        case TAG_LIBRARY: app_set_library(line); break;
        case TAG_SLIDES: snprintf(A.slides, sizeof(A.slides), "%s", line); break;
        case TAG_OUTPUT: snprintf(A.output, sizeof(A.output), "%s", line); break;
        case TAG_VIDEOS: app_add_video(line); break;
        case TAG_PDF: app_open(line, -1, -1, true); break;
        }
    }
}

static void handle_drops(void) {
    // files the system asks us to open (Finder's Open With, the Dock icon): like files dropped on
    // the library, not on the form's fields
    char sys[PATH_LEN];
    while (plat_take_opened_file(sys, sizeof(sys))) {
        if (DirectoryExists(sys)) app_set_library(sys);
        else if (is_video_file(sys) || ends_with_ci(sys, ".pdf")) app_open(sys, -1, -1, true);
    }
    if (!IsFileDropped()) return;
    FilePathList files = LoadDroppedFiles();
    Vector2 m = inp_mouse();
    for (unsigned i = 0; i < files.count; i++) {
        const char *p = files.paths[i];
        if (DirectoryExists(p)) {
            if (A.view == VIEW_NEW && CheckCollisionPointRec(m, A.slides_rect)) snprintf(A.slides, sizeof(A.slides), "%s", p);
            else if (A.view == VIEW_NEW && CheckCollisionPointRec(m, A.output_rect)) snprintf(A.output, sizeof(A.output), "%s", p);
            else if (A.view == VIEW_LIBRARY) app_set_library(p);
            else toast(false, "Drop folders onto the Slides or Output field", NULL);
        } else if (is_video_file(p)) {
            if (A.view == VIEW_NEW) app_add_video(p);   // queue for transcription
            else app_open(p, -1, -1, true);             // watch it
        } else if (ends_with_ci(p, ".pdf")) {
            app_open(p, -1, -1, true);
        }
    }
    UnloadDroppedFiles(files);
}

/* ---------------------------------------------------------------- playback speed */

static const double SPEEDS[] = { 1, 1.25, 1.5, 2, 3 };
#define NSPEEDS ((int)(sizeof(SPEEDS) / sizeof(SPEEDS[0])))

static void speed_label(double speed, char *out, int outlen) { snprintf(out, outlen, "%g\u00D7", speed); }   // "1.5×"

void app_set_voice(int filters) {
    A.voice = filters;
    for (int i = 0; i < A.ntabs; i++) if (A.tabs[i].kind == TAB_VIDEO) video_set_voice(A.tabs[i].video, filters);
    app_save_settings();
}

void app_set_video_speed(Video *v, double speed) {
    video_set_speed(v, speed);
    A.video_speed = video_speed(v);   // videos opened later start at the same speed
}

// One step faster (dir > 0) or slower through SPEEDS
static void step_speed(Video *v, int dir) {
    int i = 0;
    while (i + 1 < NSPEEDS && SPEEDS[i] < video_speed(v) - 0.01) i++;
    i = i + dir < 0 ? 0 : (i + dir >= NSPEEDS ? NSPEEDS - 1 : i + dir);
    app_set_video_speed(v, SPEEDS[i]);
    char label[16];
    speed_label(SPEEDS[i], label, sizeof(label));
    toast(false, "Speed %s", label);
}

/* ---------------------------------------------------------------- skipping and holding */

#define SKIP_SECONDS 10.0
#define HOLD_DELAY 0.4      // a press on the picture this long becomes a hold
#define BOOST_SPEED 3.0     // playback speed while holding

static void toggle_play(Video *v) {
    video_playing(v) ? video_pause(v) : video_play(v);
    A.last_activity = GetTime();
}

// Seeks by `seconds` (negative: back); skips in the same direction within a second add up on screen
static void skip(Video *v, double seconds) {
    double now = GetTime();
    if (now - PG.skip_t > 1.0 || (PG.skip_total < 0) != (seconds < 0)) PG.skip_total = 0;
    PG.skip_total += seconds;
    PG.skip_t = now;
    video_seek(v, video_time(v) + seconds);
}

static void start_boost(Video *v) {
    PG.boost = v;
    PG.boost_from = video_speed(v);
    PG.boost_paused = !video_playing(v);
    video_set_speed(v, BOOST_SPEED);   // not the remembered speed: this lasts only while held
    if (PG.boost_paused) video_play(v);
}

static void end_boost(void) {
    Video *v = PG.boost;
    PG.boost = NULL;
    if (!v) return;
    if (fabs(video_speed(v) - BOOST_SPEED) < 0.01) video_set_speed(v, PG.boost_from);   // unless < or > changed it
    if (PG.boost_paused) video_pause(v);
}

// Presses on the picture (left or right half): click, double click and hold
static void picture_gestures(Rectangle pic, Video *v, bool blocked) {
    double now = GetTime();
    bool down = inp_down(MOUSE_BUTTON_LEFT);
    if (PG.boost && (PG.boost != v || !down)) end_boost();
    ui_register("item", "picture left", NULL, (Rectangle){ pic.x, pic.y, pic.width / 2, pic.height }, true);
    ui_register("item", "picture right", NULL, (Rectangle){ pic.x + pic.width / 2, pic.y, pic.width / 2, pic.height }, true);

    if (!blocked && ui_hover(pic) && inp_pressed(MOUSE_BUTTON_LEFT)) {
        int side = inp_mouse().x < pic.x + pic.width / 2 ? -1 : 1;
        if (PG.clicks > 0 && side == PG.click_side && now - PG.click_t < plat_double_click_interval()) {
            // the second click of a double click undoes the first one's play/pause, then each skips
            if (PG.clicks == 1) toggle_play(v);
            PG.clicks++;
            PG.click_t = now;
            skip(v, side * SKIP_SECONDS);
        } else {
            PG.pressed = true;
            PG.held = false;
            PG.press_t = now;
            PG.press_side = side;
            PG.clicks = 0;
        }
    }
    if (!PG.pressed) return;
    if (!down) {
        PG.pressed = false;
        if (!PG.held) {   // a click: playback toggles at once, a second click may still turn it into a skip
            toggle_play(v);
            PG.clicks = 1;
            PG.click_t = now;
            PG.click_side = PG.press_side;
        }
    } else if (!PG.held && now - PG.press_t >= HOLD_DELAY) {
        PG.held = true;
        start_boost(v);
    }
}

// Feedback drawn over the picture: "3x >>" while holding, the skipped seconds on their side
static void draw_gesture_feedback(Rectangle pic, Video *v) {
    if (PG.boost == v) {
        Rectangle pill = { roundf(pic.x + pic.width / 2 - 40), pic.y + 18, 80, 30 };
        ui_rounded(pill, 1.0f, (Color){ 0, 0, 0, 150 });
        char label[16];
        snprintf(label, sizeof(label), "%g\u00D7", BOOST_SPEED);
        ui_text_in(F.bold, label, (Rectangle){ pill.x + 14, pill.y, 30, pill.height }, 0, WHITE);
        ui_icon(ICON_PLAY, (Rectangle){ pill.x + 40, pill.y + 8, 14, 14 }, WHITE);
        ui_icon(ICON_PLAY, (Rectangle){ pill.x + 49, pill.y + 8, 14, 14 }, WHITE);
    }
    double age = GetTime() - PG.skip_t;
    if (age < 0.8 && PG.skip_total != 0) {
        float a = (float)fmin(1, (0.8 - age) / 0.25);   // fades out over the last quarter second
        bool back = PG.skip_total < 0;
        Vector2 c = { roundf(pic.x + pic.width * (back ? 0.18f : 0.82f)), roundf(pic.y + pic.height / 2) };
        ui_circle(c, 46, Fade(BLACK, 0.45f * a));
        ui_icon(back ? ICON_REWIND : ICON_FORWARD, (Rectangle){ c.x - 15, c.y - 26, 30, 30 }, Fade(WHITE, a));
        char label[32];
        snprintf(label, sizeof(label), "%s%g s", back ? "\u2212" : "+", fabs(PG.skip_total));
        ui_text_in(F.bold, label, (Rectangle){ c.x - 40, c.y + 6, 80, 20 }, 1, Fade(WHITE, a));
    }
}

// A round-arrow button with "10" inside, like the skip buttons of iOS players
static bool skip_button(Rectangle r, int dir) {
    bool over = ui_hover(r);
    if (over) ui_rounded(r, 0.3f, (Color){ 255, 255, 255, 26 });
    Rectangle ic = { r.x + r.width / 2 - 13, r.y + r.height / 2 - 13, 26, 26 };
    Color c = WHITE;
    ui_icon(dir < 0 ? ICON_REWIND : ICON_FORWARD, ic, c);
    ui_text_in(F.tiny, "10", (Rectangle){ ic.x, ic.y + 2, ic.width, ic.height }, 1, c);
    if (over) {
        ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
        ui_tooltip(dir < 0 ? "Back 10 s (\u2190, or double-click the left side)" : "Forward 10 s (\u2192, or double-click the right side)");
    }
    return ui_clicked(r, dir < 0 ? "Back 10 seconds" : "Forward 10 seconds");
}

static void show_space(int k) {
    if (k == A.space && A.view == VIEW_LIBRARY) return;
    remember_position();
    app_enter_space(k);
    A.view = VIEW_LIBRARY;
}

static void handle_shortcuts(void) {
    bool text = ui_text_focused();
    Tab *t = app_active_tab();
    if (!text && !inp_mod() && A.view == VIEW_LIBRARY) {
        if (inp_key_pressed(KEY_BACKSPACE)) app_go_back();
        if (t && t->kind == TAB_VIDEO) {
            Video *v = t->video;
            double step = inp_key_down(KEY_LEFT_SHIFT) ? 3 * SKIP_SECONDS : SKIP_SECONDS;
            if (inp_key_pressed(KEY_SPACE) || inp_key_pressed(KEY_K)) video_playing(v) ? video_pause(v) : video_play(v);
            if (inp_key_pressed(KEY_LEFT) || inp_key_repeat(KEY_LEFT) || inp_key_pressed(KEY_J)) skip(v, -step);
            if (inp_key_pressed(KEY_RIGHT) || inp_key_repeat(KEY_RIGHT) || inp_key_pressed(KEY_L)) skip(v, step);
            if (inp_key_pressed(KEY_UP)) video_set_volume(v, video_volume(v) + 0.1f);
            if (inp_key_pressed(KEY_DOWN)) video_set_volume(v, video_volume(v) - 0.1f);
            // < and > as typed (they sit on different keys depending on the keyboard layout)
            for (int c; (c = inp_char());) {
                if (c == '>') step_speed(v, 1);
                if (c == '<') step_speed(v, -1);
            }
            if (inp_key_pressed(KEY_ESCAPE)) A.speed_menu = A.voice_menu = false;
        }
    }
    if (text || !inp_mod()) return;
    // Cmd+\ or Cmd+Alt+S (like Preview) toggles the sidebar
    if (inp_key_pressed(KEY_BACKSLASH) || (inp_key_down(KEY_LEFT_ALT) && inp_key_pressed(KEY_S))) app_set_sidebar(!A.sidebar_open);
    if (inp_key_pressed(KEY_ONE)) show_space(0);
    if (inp_key_down(KEY_LEFT_ALT) && A.nspaces > 1) {   // Cmd+Alt+Right, Left: the next group of tabs, the one before
        int step = inp_key_pressed(KEY_RIGHT) ? 1 : inp_key_pressed(KEY_LEFT) ? A.nspaces - 1 : 0;
        if (step) {
            show_space((A.space + step) % A.nspaces);
            return;
        }
    }
    if (inp_key_pressed(KEY_TWO)) A.view = VIEW_NEW;
    if (inp_key_pressed(KEY_THREE)) A.view = VIEW_COURSES;
    if (inp_key_pressed(KEY_COMMA)) A.view = VIEW_SETTINGS;
    if (inp_key_pressed(KEY_O)) plat_dialog_open(DLG_PDF, "Open a PDF", TAG_PDF);
    if (A.view != VIEW_LIBRARY) return;
    if (inp_key_pressed(KEY_W) && A.ntabs) app_close_tab(A.active);
    if (inp_key_pressed(KEY_F) && t && t->kind == TAB_PDF) {   // find in the document: the bar, its field focused
        A.find_open = true;
        A.find_focus = true;
    }
    if (inp_key_pressed(KEY_LEFT_BRACKET)) app_go_back();
    if (inp_key_pressed(KEY_TAB) && A.ntabs) set_active((A.active + 1) % A.ntabs);
}

/* ================================================================ sidebar */

static void nav_item(Rectangle r, const char *label, int icon, int view) {
    bool active = A.view == view && (view != VIEW_LIBRARY || !A.space), hover = ui_hover(r);
    if (active || hover) ui_rounded(r, 0.25f, active ? T.surface : (Color){ 255, 255, 255, 10 });
    if (hover) ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
    ui_icon(icon, (Rectangle){ r.x + 12, r.y + (r.height - 16) / 2, 16, 16 }, active ? T.accent : T.muted);
    ui_text_in(active ? F.bold : F.ui, label, (Rectangle){ r.x + 38, r.y, r.width - 70, r.height }, 0, active ? T.text : T.muted);
    if (!ui_clicked(r, label)) return;
    if (view == VIEW_LIBRARY) show_space(0);
    else A.view = view;
}

// The open courses, under Courses: a click shows a course's tabs. Returns the height they take.
static float draw_spaces(Rectangle r) {
    static float scroll;
    int n = A.nspaces - 1;
    if (n <= 0) return 0;
    const float row = 30;
    Rectangle list = { r.x, r.y, r.width, fminf(n, 5) * row };
    if (ui_hover(list)) scroll -= inp_scroll().y;
    scroll = fmaxf(0, fminf(scroll, n * row - list.height));
    int close = -1;
    ui_clip(list);
    DrawRectangleRec((Rectangle){ r.x + 19, r.y, 1, list.height }, T.border);
    for (int k = 1; k < A.nspaces; k++) {
        Rectangle it = { r.x + 28, r.y + (k - 1) * row - scroll, r.width - 28, row - 2 };
        if (it.y + it.height < list.y || it.y > list.y + list.height) continue;
        bool shown = k == A.space && A.view == VIEW_LIBRARY, hover = ui_hover(it), visible = it.y >= list.y - 1 && it.y + it.height <= list.y + list.height + 1;
        const char *name = A.spaces[k].name;
        if (shown || hover) ui_rounded(it, 0.25f, shown ? T.surface : (Color){ 255, 255, 255, 10 });
        Rectangle x = { it.x + it.width - 26, it.y + 2, 24, 24 };
        char label[300], count[16];
        snprintf(label, sizeof(label), "Close the tabs of %s", name);
        bool on_x = hover && ui_hover(x);
        ui_text_in(shown ? F.bold : F.ui, name, (Rectangle){ it.x + 10, it.y, it.width - 40, it.height }, 0, shown ? T.text : T.muted);
        if (hover) {
            if (ui_icon_button(x, ICON_X, label, true)) close = k;
            ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
            if (!on_x) ui_tooltip(name);
        } else {
            snprintf(count, sizeof(count), "%d", app_space_tabs(k));
            ui_text_in(F.small, count, (Rectangle){ x.x, x.y, x.width - 6, x.height }, 2, T.faint);
        }
        snprintf(label, sizeof(label), "tabs:%s", name);
        if (on_x) {
            if (visible) ui_register("item", label, NULL, it, true);
        } else if (ui_clicked(it, visible ? label : NULL)) {
            show_space(k);
        }
    }
    ui_unclip();
    if (close > 0) app_close_space(close);
    return list.height + 6;
}

static bool update_restart;   // the user asked to restart into the new version

// A newer eLecTra: a card at the foot of the sidebar offers it, then follows the download. It
// replaces this one when the user restarts. Returns the height it takes, 0 when there is none.
static float draw_update(Rectangle r) {
    int st = update_state();
    if (st != UPDATE_AVAILABLE && st != UPDATE_RUNNING && st != UPDATE_READY && st != UPDATE_FAILED) return 0;
    char title[128], what[512];
    snprintf(title, sizeof(title), "eLecTra %s", update_version());
    update_message(what, sizeof(what));
    if (st == UPDATE_AVAILABLE) snprintf(what, sizeof(what), "A new version is available");
    else if (st == UPDATE_READY) snprintf(what, sizeof(what), A.run.running ? "Ready, once the transcription ends" : "Ready to install");
    ui_rounded(r, 0.12f, T.surface);
    float x = r.x + 12, w = r.width - 24;
    ui_text_in(F.bold, title, (Rectangle){ x, r.y + 9, w, 20 }, 0, T.text);
    ui_text_in(F.small, what, (Rectangle){ x, r.y + 30, w, 18 }, 0, st == UPDATE_FAILED ? T.danger : T.muted);
    if (st == UPDATE_FAILED && ui_hover(r)) ui_tooltip(what);
    if (st == UPDATE_RUNNING) {
        Rectangle bar = { x, r.y + 68, w, 3 };
        ui_rounded(bar, 1, T.border);
        ui_rounded((Rectangle){ bar.x, bar.y, bar.width * (float)update_progress(), bar.height }, 1, T.accent);
        return r.height + 10;
    }
    Rectangle b = { x, r.y + 55, w / 2 - 4, 28 }, news = { x + w / 2 + 4, r.y + 55, w / 2 - 4, 28 };
    if (st == UPDATE_READY) {
        if (!A.run.running && ui_button(b, "Restart", BTN_PRIMARY, ICON_NONE)) update_restart = true;
    } else if (ui_button(b, st == UPDATE_FAILED ? "Retry" : "Update", BTN_PRIMARY, ICON_NONE)) update_start();
    if (ui_button(news, "What's new", BTN_GHOST, ICON_NONE)) plat_open(update_page());
    return r.height + 10;
}

static void draw_sidebar(Rectangle r) {
    DrawRectangleRec(r, T.sidebar);
    DrawRectangleRec((Rectangle){ r.x + r.width - 1, r.y, 1, r.height }, T.border);

    Rectangle logo = { r.x + 18, r.y + 18, 32, 32 };
    ui_rounded(logo, 0.35f, T.accent);
    ui_icon(ICON_SPARK, inset(logo, 7), WHITE);
    ui_text(F.title, "eLecTra", logo.x + 44, logo.y - 1, T.text);
    ui_text(F.small, "Lecture notes studio", logo.x + 44, logo.y + 21, T.muted);
    if (ui_icon_button((Rectangle){ r.x + r.width - 40, r.y + 20, 28, 28 }, ICON_SIDEBAR, "Hide sidebar (Cmd+\\)", true))
        app_set_sidebar(false);

    float y = r.y + 70;
    nav_item((Rectangle){ r.x + 10, y, r.width - 20, 34 }, "Library", ICON_LIBRARY, VIEW_LIBRARY);
    y += 38;
    Rectangle nr = { r.x + 10, y, r.width - 20, 34 };
    nav_item(nr, "New transcription", ICON_SPARK, VIEW_NEW);
    if (A.run.running) ui_spinner((Vector2){ nr.x + nr.width - 18, nr.y + nr.height / 2 }, 7, T.accent);
    y += 38;
    Rectangle cr = { r.x + 10, y, r.width - 20, 34 };
    nav_item(cr, "Courses", ICON_COURSES, VIEW_COURSES);
    if (CO.loading || CO.course_loading || CO.opening[0]) ui_spinner((Vector2){ cr.x + cr.width - 18, cr.y + cr.height / 2 }, 7, T.accent);
    y += 38;
    y += draw_spaces((Rectangle){ r.x + 10, y, r.width - 20, 0 });
    nav_item((Rectangle){ r.x + 10, y, r.width - 20, 34 }, "Settings", ICON_GEAR, VIEW_SETTINGS);
    y += 50;

    DrawRectangleRec((Rectangle){ r.x + 18, y, r.width - 36, 1 }, T.border);
    y += 14;
    ui_text(F.small, "LIBRARY", r.x + 20, y + 6, T.faint);
    if (ui_icon_button((Rectangle){ r.x + r.width - 74, y, 28, 28 }, ICON_REFRESH, "Refresh", A.library[0] != 0)) app_scan_library();
    if (ui_icon_button((Rectangle){ r.x + r.width - 44, y, 28, 28 }, ICON_FOLDER, "Choose library folder", !plat_dialog_busy()))
        plat_dialog_open(DLG_FOLDER, "Choose the folder with your lecture PDFs", TAG_LIBRARY);
    y += 30;

    char shown[512];
    ellipsize_start(F.small, A.library[0] ? A.library : "No folder selected", r.width - 40, shown, sizeof(shown));
    ui_text(F.small, shown, r.x + 20, y, T.muted);
    y += 24;

    float uh = draw_update((Rectangle){ r.x + 10, r.y + r.height - 104, r.width - 20, 94 });
    Rectangle list = { r.x, y, r.width - 1, r.y + r.height - y - 8 - uh };
    if (A.nlib == 0) {
        const char *hint = A.library[0] ? "No PDFs in this folder" : "Choose a folder with lecture PDFs";
        ui_text_in(F.small, hint, (Rectangle){ r.x + 20, y + 4, r.width - 40, 20 }, 0, T.faint);
        return;
    }

    const float item_h = 32;
    float content = A.nlib * (item_h + 2);
    if (ui_hover(list)) A.lib_scroll -= inp_scroll().y;
    A.lib_scroll = fmaxf(0, fminf(A.lib_scroll, content - list.height));
    if (content <= list.height) A.lib_scroll = 0;

    Tab *cur = app_active_tab();
    ui_clip((Rectangle){ fmaxf(0, list.x), list.y, list.width + fminf(0, list.x), list.height });
    for (int i = 0; i < A.nlib; i++) {
        Rectangle it = { r.x + 10, list.y + i * (item_h + 2) - A.lib_scroll, r.width - 20, item_h };
        if (it.y + it.height < list.y || it.y > list.y + list.height) continue;
        bool open = cur && !strcmp(app_tab_path(cur), A.lib[i].path) && A.view == VIEW_LIBRARY;
        bool hover = ui_hover(it) && ui_hover(list);
        if (open) ui_rounded(it, 0.25f, T.accent_soft);
        else if (hover) ui_rounded(it, 0.25f, T.surface);
        if (hover) {
            ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
            ui_tooltip(A.lib[i].name);
        }
        ui_icon(ICON_DOC, (Rectangle){ it.x + 10, it.y + 8, 16, 16 }, open ? T.accent_hi : T.muted);
        ui_text_in(F.ui, A.lib[i].name, (Rectangle){ it.x + 34, it.y, it.width - 42, it.height }, 0, open ? T.text : T.muted);
        bool visible = it.y >= list.y - 1 && it.y + it.height <= list.y + list.height + 1;
        if (ui_clicked(it, visible ? A.lib[i].name : NULL) && ui_hover(list)) app_open(A.lib[i].path, -1, -1, true);
    }
    ui_unclip();
}

/* ================================================================ library view */

// Moves a tab along the bar; those it passes slide over to make room
static void move_tab(int from, int to, float tab_w) {
    int step = to > from ? 1 : -1;
    for (int i = from; i != to; i += step) {
        Tab t = A.tabs[i];
        A.tabs[i] = A.tabs[i + step];
        A.tabs[i].slide += step * tab_w;
        A.tabs[i + step] = t;
        if (A.active == i) A.active = i + step;
        else if (A.active == i + step) A.active = i;
    }
}

// Dragged well below the bar, a tab is on its way to one side of the view
static bool below_bar(Rectangle bar) { return inp_mouse().y > bar.y + bar.height + 30; }

// The tab being dragged goes to the place nearest the pointer. Returns whether one is (its release
// is not a click). The tab shown stays the same. Dropped over the view, it is shown on that side.
static bool drag_tabs(Rectangle r, float tab_w) {
    float mx = inp_mouse().x, first = r.x + 8;
    for (int i = 0; i < A.ntabs; i++) A.tabs[i].slide *= expf(-GetFrameTime() * 18);
    for (int i = 0; i < A.ntabs; i++) {
        Tab *t = &A.tabs[i];
        if (!t->held) continue;
        if (!t->dragged && fabsf(mx - (first + i * tab_w + t->grab)) > 5) t->dragged = A.ntabs > 1;
        bool dragged = t->dragged;
        if (dragged) {
            float x = fmaxf(0, fminf(mx - t->grab - first, (A.ntabs - 1) * tab_w));
            int to = below_bar(r) ? i : (int)roundf(x / tab_w);
            if (to != i) move_tab(i, to, tab_w);
            t = &A.tabs[to];
            t->slide = x - to * tab_w;
            i = to;
        }
        if (!inp_down(MOUSE_BUTTON_LEFT)) {   // it eases into its place
            t->held = t->dragged = false;
            if (dragged && below_bar(r)) app_open_beside(i, mx < r.x + r.width / 2);
        }
        return dragged;
    }
    return false;
}

// One tab; returns whether to close it. still: a tab is being dragged, and only that happens
static bool draw_tab(int i, Rectangle t, bool still) {
    Tab *tab = &A.tabs[i];
    bool active = i == A.active, hover = !still && ui_hover(t), close = false;
    if (active || hover || tab->dragged || tab->beside) {
        Color c = tab->dragged ? T.surface : active || tab->beside ? T.panel : T.sidebar;
        ui_rounded(t, 0.3f, c);
        DrawRectangleRec((Rectangle){ t.x, t.y + t.height / 2, t.width, t.height / 2 }, c);
    }
    if (active || tab->beside) DrawRectangleRec((Rectangle){ t.x + 8, t.y, t.width - 16, 2 }, active ? T.accent : T.muted);
    if (hover) {
        ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
        if (!tab->held) ui_tooltip(app_tab_path(tab));
        if (inp_pressed(MOUSE_BUTTON_MIDDLE)) close = true;
    }
    int icon = ICON_DOC;
    Color ic = T.accent;
    if (tab->kind == TAB_COURSE) icon = ICON_COURSES;
    else if (tab->kind != TAB_PDF) { icon = ICON_VIDEO; ic = T.teal; }
    else if (!in_library(app_tab_path(tab))) { icon = ICON_SLIDES; ic = T.teal; }
    if (tab->kind == TAB_LOADING && !tab->pending->failed)
        ui_spinner((Vector2){ t.x + 17.5f, t.y + t.height / 2 }, 6, T.teal);
    else ui_icon(icon, (Rectangle){ t.x + 10, t.y + (t.height - 15) / 2, 15, 15 }, active ? ic : T.muted);
    // side by side: a button on every other tab, and on the two shown to end it
    bool shown_two = beside_index() >= 0, pair = shown_two && (active || tab->beside);
    bool split_btn = t.width > 130 && (pair || (hover && !active));
    ui_text_in(active ? F.bold : F.ui, app_tab_title(tab), (Rectangle){ t.x + 32, t.y, t.width - 32 - (split_btn ? 56 : 30), t.height }, 0,
               active || tab->beside ? T.text : T.muted);
    char name[600];
    snprintf(name, sizeof(name), "tab:%s", app_tab_title(tab));
    if (still) {
        ui_register("item", name, NULL, t, true);
        return false;
    }
    Rectangle x = { t.x + t.width - 26, t.y + (t.height - 22) / 2, 22, 22 };
    Rectangle sb = { x.x - 24, x.y, 22, 22 };
    if (hover && inp_pressed(MOUSE_BUTTON_LEFT) && !ui_hover(x) && !(split_btn && ui_hover(sb))) {
        tab->held = true;
        tab->grab = inp_mouse().x - t.x;
    }
    if (ui_clicked(t, name)) set_active(i);
    if (split_btn && ui_icon_button(sb, ICON_SPLIT, pair ? "Show one tab only" : "Show beside the open tab", true)) {
        if (pair) app_close_beside();
        else app_open_beside(i, false);
    }
    if ((hover || active || tab->beside) && ui_icon_button(x, ICON_X, "Close tab", true)) close = true;
    return close;
}

static void draw_tabs(Rectangle r) {
    DrawRectangleRec(r, T.bg);
    DrawRectangleRec((Rectangle){ r.x, r.y + r.height - 1, r.width, 1 }, T.border);
    float tw = fminf(230, (r.width - 16) / (float)A.ntabs);
    bool dragging = drag_tabs(r, tw);
    int close_idx = -1, on_top = -1;
    for (int k = 0; k <= A.ntabs; k++) {   // the dragged tab last, over the others
        int i = k < A.ntabs ? k : on_top;
        if (i < 0) break;
        if (k < A.ntabs && A.tabs[i].dragged) {
            on_top = i;
            continue;
        }
        if (draw_tab(i, (Rectangle){ r.x + 8 + i * tw + A.tabs[i].slide, r.y + 6, tw - 4, r.height - 6 }, dragging)) close_idx = i;
    }
    if (close_idx >= 0) app_close_tab(close_idx);
}

// Left part shared by every toolbar: sidebar toggle (when hidden) and back
static float toolbar_left(Rectangle r) {
    float x = r.x + 10, cy = r.y + (r.height - 30) / 2;
    if (!A.sidebar_open && r.x <= A.main_rect.x + 1) {
        if (ui_icon_button((Rectangle){ x, cy, 30, 30 }, ICON_SIDEBAR, "Show sidebar (Cmd+\\)", true)) app_set_sidebar(true);
        x += 34;
    }
    if (ui_icon_button((Rectangle){ x, cy, 30, 30 }, ICON_BACK, "Back (Cmd+[)", A.nhist > 0)) app_go_back();
    x += 38;
    DrawRectangleRec((Rectangle){ x, r.y + 12, 1, r.height - 24 }, T.border);
    return x + 12;
}

static void toolbar_title(Rectangle r, const char *title, float left, float right) {
    // in minimal mode the title sits in the middle, like Preview
    if (A.sidebar_open) return;
    if (right - left - 24 < 40) return;   // no room
    float w = fminf(ui_measure(F.bold, title).x, right - left - 24);
    float x = fmaxf(left + 12, fminf(r.x + (r.width - w) / 2, right - 12 - w));
    ui_text_in(F.bold, title, (Rectangle){ x, r.y, w + 1, r.height }, 0, T.text);
}

// The toolbars' last button: the document's folder in Finder (or the platform's file manager)
static bool reveal_button(Rectangle r) {
    char tip[64];
    snprintf(tip, sizeof(tip), "Show in %s", PLAT_FILE_MANAGER);
    return ui_icon_button(r, ICON_FOLDER, tip, true);
}

#define FIND_LABEL "Find in document"

void app_close_find(void) {
    A.find_open = false;
    if (!strcmp(ui_focused_label(), FIND_LABEL)) ui_clear_focus();
}

// The find bar, from x to at most right: a field, "3 of 17", previous, next and close. Enter and
// Cmd+G go to the next match, Shift with them to the previous one, Esc closes. Returns where it ends.
static float draw_find_bar(Rectangle r, PdfDoc *d, float x, float right) {
    float cy = r.y + (r.height - 30) / 2;
    float fw = fminf(240, right - x - 86 - 3 * 32);
    if (fw < 90) fw = 90;
    bool had_focus = !strcmp(ui_focused_label(), FIND_LABEL);
    if (A.find_focus) {
        ui_focus_field(A.find_q, FIND_LABEL);
        A.find_focus = false;
        had_focus = true;
    }
    bool shift = inp_key_down(KEY_LEFT_SHIFT) || inp_key_down(KEY_RIGHT_SHIFT);
    bool enter = had_focus && (inp_key_pressed(KEY_ENTER) || inp_key_pressed(KEY_KP_ENTER));
    bool esc = had_focus && inp_key_pressed(KEY_ESCAPE);
    ui_textfield((Rectangle){ x, cy, fw, 30 }, A.find_q, sizeof(A.find_q), FIND_LABEL);
    pdf_find(d, A.find_q);
    if (enter) {
        pdf_find_step(d, shift ? -1 : 1);
        ui_focus_field(A.find_q, FIND_LABEL);   // the field keeps the keyboard for the next Enter
    }
    if (inp_mod() && inp_key_pressed(KEY_G)) pdf_find_step(d, shift ? -1 : 1);
    if (esc) {
        app_close_find();
        return x;
    }
    x += fw + 8;
    int cur, count;
    bool done;
    pdf_find_status(d, &cur, &count, &done);
    char label[48] = "";
    if (A.find_q[0]) {
        if (count) snprintf(label, sizeof(label), "%d of %d%s", cur, count, done ? "" : "+");
        else snprintf(label, sizeof(label), done ? "No matches" : "Searching...");
    }
    ui_text_in(F.small, label, (Rectangle){ x, r.y, 78, r.height }, 0, count || !done ? T.muted : T.danger);
    ui_register("item", "find status", label, (Rectangle){ x, r.y, 78, r.height }, true);
    x += 82;
    if (ui_icon_button((Rectangle){ x, cy, 30, 30 }, ICON_UP, "Previous match (Shift+Enter)", count > 0)) pdf_find_step(d, -1);
    x += 32;
    if (ui_icon_button((Rectangle){ x, cy, 30, 30 }, ICON_DOWN, "Next match (Enter)", count > 0)) pdf_find_step(d, 1);
    x += 32;
    if (ui_icon_button((Rectangle){ x, cy, 30, 30 }, ICON_X, "Close the find bar (Esc)", true)) {
        app_close_find();
        pdf_find(d, "");
    }
    return x + 32;
}

static bool pane_active = true;   // the side being drawn has the keyboard, the find bar and the menus

static void draw_pdf_toolbar(Rectangle r, PdfDoc *d) {
    bool find = A.find_open && pane_active, tight = find && r.width < 640;   // the find bar takes the zoom buttons' place
    DrawRectangleRec(r, T.panel);
    DrawRectangleRec((Rectangle){ r.x, r.y + r.height - 1, r.width, 1 }, T.border);
    float cy = r.y + (r.height - 30) / 2;
    char buf[128];
    if (find && r.width < 520) {   // no room for anything else
        draw_find_bar(r, d, r.x + 12, r.x + r.width - 4);
        return;
    }

    float x = toolbar_left(r);
    snprintf(buf, sizeof(buf), r.width < 460 || tight ? "%d / %d" : "Page %d of %d", pdf_current_page(d) + 1, pdf_page_count(d));
    float pw = ui_measure(F.ui, buf).x;
    ui_text_in(F.ui, buf, (Rectangle){ x, r.y, pw + 2, r.height }, 0, T.muted);
    float left = x + pw;

    float rx = r.x + r.width - 10;
    rx -= 30;
    if (reveal_button((Rectangle){ rx, cy, 30, 30 })) plat_reveal(pdf_path(d));
    if (!tight) {
        rx -= 12;
        DrawRectangleRec((Rectangle){ rx, r.y + 12, 1, r.height - 24 }, T.border);
        rx -= 38;
        if (ui_icon_button((Rectangle){ rx, cy, 30, 30 }, ICON_FIT, "Fit width (0)", true)) pdf_fit_width(d);
        if (pdf_is_fit_width(d)) DrawRectangleRec((Rectangle){ rx + 9, cy + 28, 12, 2 }, T.accent);
        rx -= 34;
        if (ui_icon_button((Rectangle){ rx, cy, 30, 30 }, ICON_ZOOM_IN, "Zoom in (+)", true)) pdf_zoom_by(d, 1.15f);
        rx -= 54;
        snprintf(buf, sizeof(buf), "%d%%", (int)roundf(pdf_zoom(d) * 100));
        ui_text_in(F.ui, buf, (Rectangle){ rx, r.y, 54, r.height }, 1, T.text);
        rx -= 32;
        if (ui_icon_button((Rectangle){ rx, cy, 30, 30 }, ICON_ZOOM_OUT, "Zoom out (-)", true)) pdf_zoom_by(d, 1 / 1.15f);
    }
    rx -= 12;
    DrawRectangleRec((Rectangle){ rx, r.y + 12, 1, r.height - 24 }, T.border);
    rx -= 38;
    if (ui_icon_button((Rectangle){ rx, cy, 30, 30 }, ICON_SEARCH, "Find in the document (Cmd+F)", true)) {
        A.find_open = !A.find_open;
        A.find_focus = A.find_open;
    }
    if (find) DrawRectangleRec((Rectangle){ rx + 9, cy + 28, 12, 2 }, T.accent);
    if (find) left = draw_find_bar(r, d, left + 16, rx - 12);
    toolbar_title(r, pdf_title(d), left, rx);
}

static void draw_video_toolbar(Rectangle r, Tab *tab) {
    Video *v = tab->video;
    DrawRectangleRec(r, T.panel);
    DrawRectangleRec((Rectangle){ r.x, r.y + r.height - 1, r.width, 1 }, T.border);
    float cy = r.y + (r.height - 30) / 2;
    float left = toolbar_left(r);
    char buf[128];
    snprintf(buf, sizeof(buf), "%dx%d%s", video_width(v), video_height(v), video_has_audio(v) ? "" : "  -  no audio");
    float w = ui_measure(F.ui, buf).x;
    ui_text_in(F.ui, buf, (Rectangle){ left, r.y, w + 2, r.height }, 0, T.muted);
    left += w;

    float rx = r.x + r.width - 10 - 30;
    if (courses_is_stream(video_path(v))) {
        if (ui_icon_button((Rectangle){ rx, cy, 30, 30 }, ICON_EXTERNAL, "Open in Webex", true)) {
            video_pause(v);
            plat_open(video_path(v));
        }
    } else if (reveal_button((Rectangle){ rx, cy, 30, 30 })) plat_reveal(video_path(v));
    // (experimental) a part of the picture, enlarged beside it
    rx -= 40;
    DrawRectangleRec((Rectangle){ rx + 34, cy + 5, 1, 20 }, T.border);
    if (tab->zoom_on) {
        if (ui_icon_button((Rectangle){ rx, cy, 30, 30 }, ICON_ZOOM_OUT, "Hide the zoomed region", true)) tab->zoom_on = tab->zoom_pick = false;
        rx -= 34;
        if (ui_icon_button((Rectangle){ rx, cy, 30, 30 }, ICON_FIT, "Choose another region", !tab->zoom_pick)) tab->zoom_pick = true;
    } else if (ui_icon_button((Rectangle){ rx, cy, 30, 30 }, ICON_ZOOM_IN, tab->zoom_pick ? "Drag over the picture" : "Zoom a region", true)) {
        tab->zoom_pick = !tab->zoom_pick;   // a new region; the previous one is offered while picking
    }
    toolbar_title(r, video_title(v), left, rx);
}

static void draw_empty_state(Rectangle r) {
    DrawRectangleRec(r, T.page_bg);
    if (!A.sidebar_open && ui_icon_button((Rectangle){ r.x + 10, r.y + 8, 30, 30 }, ICON_SIDEBAR, "Show sidebar (Cmd+\\)", true))
        app_set_sidebar(true);
    float cx = r.x + r.width / 2, cy = r.y + r.height / 2 - 40;
    ui_circle((Vector2){ cx, cy - 20 }, 34, T.surface);
    ui_icon(ICON_DOC, (Rectangle){ cx - 18, cy - 38, 36, 36 }, T.muted);
    ui_text_in(F.title, "No document open", (Rectangle){ r.x, cy + 26, r.width, 28 }, 1, T.text);
    ui_text_in(F.ui, "Pick a lecture from the library, or drop a PDF or a video anywhere in this window.",
               (Rectangle){ r.x, cy + 58, r.width, 20 }, 1, T.muted);
    ui_text_in(F.small, "Slide and video badges inside the notes open the slides and the recording at the right moment.",
               (Rectangle){ r.x, cy + 80, r.width, 20 }, 1, T.faint);
    Rectangle b = { cx - 100, cy + 116, 200, 36 };
    if (!A.library[0]) {
        if (ui_button(b, "Choose library folder", BTN_PRIMARY, ICON_FOLDER) && !plat_dialog_busy())
            plat_dialog_open(DLG_FOLDER, "Choose the folder with your lecture PDFs", TAG_LIBRARY);
    } else if (ui_button(b, "Open a PDF...", BTN_SECONDARY, ICON_DOC) && !plat_dialog_busy()) {
        plat_dialog_open(DLG_PDF, "Open a PDF", TAG_PDF);
    }
}

static void draw_pdf(Rectangle view, PdfDoc *d) {
    PdfViewResult res = pdf_view(d, view, A.dpi, !plat_dialog_busy(), pane_active);
    char path[PATH_LEN];
    snprintf(path, sizeof(path), "%s", pdf_path(d));   // following a link may change tabs
    if (res.jumped) push_history_at(path, res.prev_scroll);
    if (res.hover_uri) {
        char desc[1024];
        app_describe_link(res.hover_uri, path, desc, sizeof(desc));
        ui_tooltip(desc);
    } else if (res.hover_page >= 0) {
        char desc[64];
        snprintf(desc, sizeof(desc), "Go to page %d", res.hover_page + 1);
        ui_tooltip(desc);
    }
    if (res.copied) {
        app_copy_text(res.copied);
        free(res.copied);
    }
    if (res.clicked_uri) {
        char uri[4096];
        snprintf(uri, sizeof(uri), "%s", res.clicked_uri);
        app_follow_link(uri, path);
    }
}

// A recording being opened: a loader and the step it is at, or why it could not open
static void draw_loading(Rectangle tb, Rectangle view, Pending *p) {
    DrawRectangleRec(tb, T.panel);
    DrawRectangleRec((Rectangle){ tb.x, tb.y + tb.height - 1, tb.width, 1 }, T.border);
    float left = toolbar_left(tb);
    if (p->resume && !CO.opening[0]) {   // after any other recording being opened
        p->resume = false;
        courses_resume(p->key, p->resume_at >= 0 ? p->resume_at : courses_position(p->key, NULL));
    }
    bool waiting = p->resume || !p->failed || !strcmp(CO.opening, p->key);
    ui_text_in(F.ui, !waiting ? "Not opened" : "Opening from Webex", (Rectangle){ left, tb.y, 300, tb.height }, 0, T.muted);

    DrawRectangleRec(view, BLACK);
    Vector2 c = { view.x + view.width / 2, view.y + view.height / 2 - 40 };
    Rectangle line = { view.x + 20, c.y + 44, view.width - 40, 26 };
    if (waiting) {
        ui_spinner(c, 22, T.accent);
        ui_text_in(F.bold, p->title, line, 1, WHITE);
        char step[96];
        snprintf(step, sizeof(step), "%s...", CO.signing_in ? "Waiting for sign-in" : CO.opening_step);
        ui_text_in(F.small, step, (Rectangle){ line.x, line.y + 28, line.width, 20 }, 1, T.muted);
        return;
    }
    ui_circle(c, 24, (Color){ T.danger.r, T.danger.g, T.danger.b, 60 });
    ui_icon(ICON_X, (Rectangle){ c.x - 11, c.y - 11, 22, 22 }, T.danger);
    ui_text_in(F.bold, p->title, line, 1, WHITE);
    ui_text_in(F.small, p->error, (Rectangle){ line.x, line.y + 28, line.width, 20 }, 1, T.muted);
    // again: a recording of the open course, or a Webex page
    const Recording *rec = NULL;
    for (int i = 0; i < CO.nrecs && !rec; i++) if (!strcmp(CO.recs[i].key, p->key)) rec = &CO.recs[i];
    bool again = rec || courses_is_stream(p->key);
    float bw = 120, by = line.y + 66, bx = c.x - (again ? bw + 6 : bw / 2);
    if (again && ui_button((Rectangle){ bx, by, bw, 32 }, "Try again", BTN_PRIMARY, ICON_REFRESH)) {
        if (rec) courses_play(rec);
        else courses_reopen(p->key, p->paused && p->resume_at >= 0 ? p->resume_at : courses_position(p->key, NULL));
        return;
    }
    if (ui_button((Rectangle){ again ? c.x + 6 : bx, by, bw, 32 }, "Close", BTN_SECONDARY, ICON_NONE)) app_close_tab(A.active);
}

// Tabs of recordings being opened: one appears as soon as the opening starts, and goes away when
// another recording is opened instead. `msg` is the error just reported (shown by a tab that
// could not open; then it is no longer shown as a toast).
static void end_loading_tabs(char *msg, bool in_sight) {
    for (int i = A.ntabs - 1; i >= 0; i--) {
        Tab *t = &A.tabs[i];
        if (t->kind != TAB_LOADING || t->pending->failed || !strcmp(t->pending->key, CO.opening)) continue;
        if (CO.opening[0]) {
            bool active = A.active == i;
            app_close_tab(i);
            if (!active && A.active > i) A.active--;
            continue;
        }
        t->pending->failed = true;
        snprintf(t->pending->error, sizeof(t->pending->error), "%s", msg[0] ? msg : "The recording could not be opened");
        if (i == A.active && A.view == VIEW_LIBRARY && in_sight) msg[0] = '\0';
    }
}

static void sync_loading_tabs(char *msg) {
    int was = A.space;
    for (int k = 0; k < A.nspaces; k++) {
        app_swap_space(k);
        end_loading_tabs(msg, k == was);
    }
    app_swap_space(was);
    if (!CO.opening[0]) return;
    for (int k = 0; k < A.nspaces; k++) {   // its tab waits in a group that was left
        if (k == was) continue;
        for (int i = 0; i < A.spaces[k].ntabs; i++) {
            const Tab *t = &A.spaces[k].tabs[i];
            if (t->kind == TAB_LOADING && !t->pending->failed && !strcmp(t->pending->key, CO.opening)) return;
        }
    }
    for (int i = 0; i < A.ntabs; i++) {
        Tab *t = &A.tabs[i];
        if (t->kind != TAB_LOADING || strcmp(t->pending->key, CO.opening) != 0) continue;
        if (t->pending->failed) {   // tried again
            t->pending->failed = false;
            t->pending->error[0] = '\0';
            if (A.active != i || A.view != VIEW_LIBRARY) remember_position();
            A.active = i;
            A.view = VIEW_LIBRARY;
        }
        if (!t->pending->path[0]) snprintf(t->pending->path, PATH_LEN, "%s", CO.opening_path);
        return;
    }
    if (CO.opening_path[0]) {   // already open: that tab, without asking Webex
        for (int i = 0; i < A.ntabs; i++) {
            if (A.tabs[i].kind != TAB_VIDEO || strcmp(video_path(A.tabs[i].video), CO.opening_path) != 0) continue;
            courses_cancel_play();
            if (A.active != i || A.view != VIEW_LIBRARY) remember_position();
            A.active = i;
            A.view = VIEW_LIBRARY;
            return;
        }
    }
    if (A.ntabs == MAX_TABS) return;   // said when it is ready
    Pending *p = calloc(1, sizeof(*p));
    if (!p) return;
    p->resume_at = -1;
    snprintf(p->key, sizeof(p->key), "%s", CO.opening);
    snprintf(p->title, sizeof(p->title), "%s", CO.opening_title);
    snprintf(p->path, sizeof(p->path), "%s", CO.opening_path);
    if (!A.back_opening) remember_position();   // where the recording was opened from (Back returns there)
    A.back_opening = false;
    A.active = insert_tab((Tab){ .kind = TAB_LOADING, .pending = p });
    A.view = VIEW_LIBRARY;
}

// (experimental) Dragging a region to zoom over the picture
static struct {
    bool dragging;
    Vector2 from;
} ZP;

static Rectangle zoom_drag_rect(Rectangle pic) {
    Vector2 m = inp_mouse();
    float x1 = fmaxf(pic.x, fminf(pic.x + pic.width, m.x)), y1 = fmaxf(pic.y, fminf(pic.y + pic.height, m.y));
    return (Rectangle){ fminf(ZP.from.x, x1), fminf(ZP.from.y, y1), fabsf(x1 - ZP.from.x), fabsf(y1 - ZP.from.y) };
}

static void zoom_use(Tab *tab, Rectangle region) {
    tab->zoom = region;
    tab->zoom_on = true;
    tab->zoom_pick = ZP.dragging = false;
    A.last_zoom = region;
    app_save_settings();
}

// Picking: a rectangle dragged over the picture becomes the zoomed region. The previous one (of
// this tab, or the last one zoomed: Webex puts the camera in the same corner) is outlined, and
// "Use the previous region" (Enter) takes it again.
static void zoom_pick(Tab *tab, Rectangle pic, Rectangle view) {
    Video *v = tab->video;
    if (inp_key_pressed(KEY_ESCAPE)) {
        tab->zoom_pick = ZP.dragging = false;
        return;
    }
    Rectangle prev = tab->zoom.width > 0 ? tab->zoom : A.last_zoom;
    bool has_prev = prev.width > 0;
    if (has_prev && !ZP.dragging) {
        Rectangle pr = { pic.x + prev.x * pic.width, pic.y + prev.y * pic.height, prev.width * pic.width, prev.height * pic.height };
        DrawRectangleLinesEx(pr, 1, (Color){ 255, 255, 255, 150 });
        if (inp_key_pressed(KEY_ENTER) || inp_key_pressed(KEY_KP_ENTER)) {
            zoom_use(tab, prev);
            return;
        }
    }
    const char *hint = "Drag over the part of the video to zoom  -  Esc cancels";
    const char *use = "Use the previous region";
    float bw = has_prev ? ui_measure(F.ui, use).x + 28 : 0;
    float hw = ui_measure(F.ui, hint).x + 32 + (has_prev ? bw + 8 : 0);
    Rectangle banner = { view.x + (view.width - hw) / 2, view.y + 14, hw, 36 };
    ui_rounded(banner, 0.5f, (Color){ 0, 0, 0, 190 });
    ui_text_in(F.ui, hint, (Rectangle){ banner.x + 16, banner.y, hw - 32 - (has_prev ? bw + 8 : 0), banner.height }, 0, WHITE);
    if (has_prev && ui_button((Rectangle){ banner.x + banner.width - bw - 4, banner.y + 4, bw, 28 }, use, BTN_SECONDARY, ICON_NONE)) {
        zoom_use(tab, prev);
        return;
    }
    bool over = ui_hover(pic) && !ui_hover(banner);
    if (over || ZP.dragging) ui_set_cursor(MOUSE_CURSOR_CROSSHAIR);
    ui_register("item", "zoom picture", NULL, pic, true);
    if (!ZP.dragging && over && inp_pressed(MOUSE_BUTTON_LEFT)) {
        ZP.dragging = true;
        ZP.from = inp_mouse();
    }
    if (!ZP.dragging) return;
    Rectangle r = zoom_drag_rect(pic);
    DrawRectangleRec(r, (Color){ T.accent.r, T.accent.g, T.accent.b, 40 });
    DrawRectangleLinesEx(r, 2, T.accent);
    if (inp_down(MOUSE_BUTTON_LEFT)) return;
    ZP.dragging = false;
    // at least a few pixels of the video, or it was a click
    float px_w = r.width / pic.width * video_width(v), px_h = r.height / pic.height * video_height(v);
    if (r.width < 6 || r.height < 6 || px_w < 8 || px_h < 8) return;
    zoom_use(tab, (Rectangle){ (r.x - pic.x) / pic.width, (r.y - pic.y) / pic.height, r.width / pic.width, r.height / pic.height });
}

// (experimental) The divider between the video and its zoomed region: dragged, it shares the width
// between them (remembered); a double click puts it back. Returns true while it has the pointer, so
// the picture does not take the press.
static bool zoom_divider(Rectangle view, float lw, float gap) {
    static bool dragging;
    static float grab;          // where on the divider it was taken
    static double last_press;   // for the double click
    float mid = view.x + lw + gap / 2;   // the middle of the gap between the video and the region
    Rectangle hit = { mid - gap, view.y, 2 * gap, view.height - CONTROLS_H };
    char value[16];
    snprintf(value, sizeof(value), "%.3f", A.zoom_split);
    ui_register("item", "Resize the zoomed region", value, hit, true);
    bool hover = ui_hover(hit);
    if (hover && inp_pressed(MOUSE_BUTTON_LEFT)) {
        double now = GetTime();
        if (now - last_press < plat_double_click_interval()) {
            A.zoom_split = ZOOM_SPLIT;
            app_save_settings();
            last_press = 0;
        } else {
            dragging = true;
            grab = inp_mouse().x - (view.x + lw);
            last_press = now;
        }
    }
    if (dragging) {
        A.zoom_split = clamp_split((inp_mouse().x - grab - view.x) / view.width);
        if (!inp_down(MOUSE_BUTTON_LEFT)) {
            dragging = false;
            app_save_settings();
        }
    }
    if (hover || dragging) {
        ui_set_cursor(MOUSE_CURSOR_RESIZE_EW);
        if (!dragging) ui_tooltip("Drag to resize the video and the zoomed region (double-click: as it was)");
    }
    // a grip in the middle of the gap: faint, brighter under the pointer
    float x = view.x + floorf(view.width * A.zoom_split) + gap / 2;
    Rectangle grip = { x - 2, hit.y + hit.height / 2 - 24, 4, 48 };
    ui_rrect(grip, 2, (Color){ 255, 255, 255, (unsigned char)(dragging ? 200 : hover ? 150 : 45) });
    return hover || dragging;
}

static void draw_video(Rectangle view, Tab *tab) {
    Video *v = tab->video;
    // (experimental) with a zoomed region: the video on the left, the region enlarged on the right
    Rectangle main_area = view, enhance_btn = { 0 };
    bool on_divider = false;
    if (tab->zoom_on && tab->zoom.width > 0) {
        DrawRectangleRec(view, BLACK);
        float lw = floorf(view.width * A.zoom_split), gap = 14;
        main_area = (Rectangle){ view.x + gap, view.y, lw - gap, view.height };
        Rectangle side = { view.x + lw + gap, view.y + 24, view.width - lw - 2 * gap, view.height - 48 };
        video_draw(v, main_area);
        Rectangle at = video_draw_region(v, tab->zoom, side, A.zoom_enhance);
        if (at.width > 0) DrawRectangleLinesEx((Rectangle){ at.x - 1, at.y - 1, at.width + 2, at.height + 2 }, 1, (Color){ 255, 255, 255, 50 });
        ui_register("item", "zoomed region", NULL, at, true);
        if (at.width > 0) {   // Enhance: below the region, or over its top right corner when it fills the height
            const char *label = "Enhance";
            float bw = ui_measure(F.ui, label).x + 46;
            Rectangle b = { at.x + at.width - bw, at.y + at.height + 10, bw, 30 };
            if (b.y + b.height > side.y + side.height + 20) b = (Rectangle){ at.x + at.width - bw - 8, at.y + 8, bw, 30 };
            enhance_btn = b;
            bool can = video_region_sharp();
            if (ui_button(b, label, A.zoom_enhance && can ? BTN_PRIMARY : BTN_SECONDARY, A.zoom_enhance && can ? ICON_CHECK : ICON_NONE) && can) {
                A.zoom_enhance = !A.zoom_enhance;
                app_save_settings();
            }
            if (ui_hover(b)) ui_tooltip(can ? "Stretch the contrast and sharpen: faint chalk stands out (it cannot add detail)"
                                            : "Needs OpenGL 3.3 shaders, not available here");
        }
        on_divider = !tab->zoom_pick && zoom_divider(view, lw, gap);
        Rectangle pr = video_picture_rect(v, main_area);
        if (!tab->zoom_pick)
            DrawRectangleLinesEx((Rectangle){ pr.x + tab->zoom.x * pr.width, pr.y + tab->zoom.y * pr.height, tab->zoom.width * pr.width,
                                              tab->zoom.height * pr.height }, 2, T.accent);
    } else {
        video_draw(v, view);
    }
    Vector2 m = inp_mouse();
    Vector2 delta = GetMouseDelta();
    bool over = ui_hover(view);
    if ((over && (delta.x != 0 || delta.y != 0)) || inp_pressed(MOUSE_BUTTON_LEFT)) A.last_activity = GetTime();

    Rectangle bar = { view.x, view.y + view.height - CONTROLS_H, view.width, CONTROLS_H };
    float cy = bar.y + bar.height - 36;
    bool narrow = bar.width < 540, tiny = bar.width < 420;   // beside another tab: without the volume, then the skip buttons
    Rectangle speed_btn = { bar.x + bar.width - (narrow ? 72 : 190), cy, 58, 30 };
    Rectangle menu = { speed_btn.x + speed_btn.width / 2 - 40, speed_btn.y - 10 - NSPEEDS * 28 - 8, 80, NSPEEDS * 28 + 8 };
    Rectangle voice_btn = { speed_btn.x - (tiny ? 40 : 116), cy, 34, 30 };
    Rectangle voice_menu = { fmaxf(bar.x + 8, fminf(bar.x + bar.width - 328, voice_btn.x + voice_btn.width / 2 - 160)), bar.y + 6 - 178, 320, 178 };
    // a click outside an open menu only closes it
    bool dismissed = false;
    if (A.voice_menu && inp_pressed(MOUSE_BUTTON_LEFT) && !ui_hover(voice_menu) && !ui_hover(voice_btn)) {
        A.voice_menu = false;
        dismissed = true;
    }
    if (A.speed_menu && inp_pressed(MOUSE_BUTTON_LEFT) && !ui_hover(menu) && !ui_hover(speed_btn)) {
        A.speed_menu = false;
        dismissed = true;
    }
    bool show = !video_playing(v) || A.scrubbing || A.speed_menu || A.voice_menu || ui_hover(bar) || GetTime() - A.last_activity < 2.5;
    if (!show && over) hide_cursor = true;   // like a video player: the pointer fades with the controls

    bool reconnecting = courses_reconnecting(video_path(v)), failed = video_failed(v);
    Rectangle sign_in_btn = { 0 };
    if (failed && !reconnecting && CO.need_sign_in) {   // the user closed the sign-in window
        Vector2 c = { view.x + view.width / 2, view.y + (view.height - CONTROLS_H) / 2 };
        Rectangle box = { c.x - 170, c.y - 48, 340, 96 };
        ui_rounded(box, 0.15f, (Color){ 0, 0, 0, 190 });
        ui_text_in(F.ui, "Your Polimi session has ended", (Rectangle){ box.x, box.y + 14, box.width, 22 }, 1, WHITE);
        sign_in_btn = (Rectangle){ c.x - 60, box.y + 48, 120, 32 };
        if (ui_button(sign_in_btn, "Sign in", BTN_PRIMARY, ICON_NONE)) {
            tab->sign_in_declined = tab->retry_asked = false;
            video_play(v);
        }
    } else if (video_seeking(v) || video_buffering(v) || reconnecting) {
        Vector2 c = { view.x + view.width / 2, view.y + (view.height - CONTROLS_H) / 2 };
        ui_circle(c, 30, (Color){ 0, 0, 0, 120 });
        ui_spinner(c, 18, WHITE);
        char what[48] = "";
        if (reconnecting) snprintf(what, sizeof(what), CO.signing_in ? "Waiting for sign-in" : "Reconnecting...");
        else if (failed) snprintf(what, sizeof(what), "Connection lost");   // tried again in a few seconds
        else if (video_buffering(v)) snprintf(what, sizeof(what), "Buffering %d%%", (int)(video_buffer_progress(v) * 100));
        if (what[0]) {
            Rectangle label = { c.x - 70, c.y + 38, 140, 22 };
            ui_rounded(label, 0.5f, (Color){ 0, 0, 0, 120 });
            ui_text_in(F.small, what, label, 1, WHITE);
        }
    }

    Rectangle pic = { view.x, view.y, view.width, view.height - CONTROLS_H };
    if (tab->zoom_pick) zoom_pick(tab, video_picture_rect(v, main_area), view);
    else ZP.dragging = false;
    // a press on a button over the picture is the button's, not a play/pause (or a double-click skip)
    if (pane_active) picture_gestures(pic, v, dismissed || A.speed_menu || A.voice_menu || tab->zoom_pick || ui_hover(enhance_btn) || ui_hover(sign_in_btn) || on_divider);
    draw_gesture_feedback(pic, v);
    if (!show) return;

    DrawRectangleGradientV((int)bar.x, (int)bar.y - 30, (int)bar.width, (int)bar.height + 30, BLANK, (Color){ 0, 0, 0, 200 });
    bool playing = video_playing(v);
    if (ui_icon_button((Rectangle){ bar.x + 14, cy, 30, 30 }, playing ? ICON_PAUSE : ICON_PLAY, playing ? "Pause (Space)" : "Play (Space)", true))
        playing ? video_pause(v) : video_play(v);

    double dur = video_duration(v), t = A.scrubbing ? A.scrub_time : video_time(v);
    char cur[32], tot[32], label[80];
    fmt_clock(t, cur, sizeof(cur));
    fmt_clock(dur, tot, sizeof(tot));
    snprintf(label, sizeof(label), "%s / %s", cur, tot);
    ui_text_in(F.ui, label, (Rectangle){ bar.x + 54, cy, 160, 30 }, 0, WHITE);

    char speed[16];
    speed_label(video_speed(v), speed, sizeof(speed));
    bool over_speed = ui_hover(speed_btn);
    if (over_speed || A.speed_menu) ui_rounded(speed_btn, 0.3f, (Color){ 255, 255, 255, A.speed_menu ? 46 : 26 });
    ui_text_in(F.bold, speed, speed_btn, 1, WHITE);
    if (over_speed) {
        ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
        ui_tooltip("Playback speed (< and >)");
    }
    if (ui_clicked(speed_btn, "Playback speed")) {
        A.speed_menu = !A.speed_menu;
        A.voice_menu = false;
    }
    if (video_has_audio(v)) {
        bool over_voice = ui_hover(voice_btn);
        if (over_voice || A.voice_menu) ui_rounded(voice_btn, 0.3f, (Color){ 255, 255, 255, A.voice_menu ? 46 : 26 });
        ui_icon(ICON_SPARK, (Rectangle){ voice_btn.x + 8, voice_btn.y + 6, 18, 18 }, A.voice ? T.accent_hi : WHITE);
        if (over_voice) {
            ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
            if (!A.voice_menu) ui_tooltip(A.voice ? "Voice filters (on)" : "Voice filters");
        }
        if (ui_clicked(voice_btn, "Voice filters")) {
            A.voice_menu = !A.voice_menu;
            A.speed_menu = false;
        }
    } else A.voice_menu = false;

    if (!tiny && skip_button((Rectangle){ speed_btn.x - 74, cy, 34, 30 }, -1)) skip(v, -SKIP_SECONDS);
    if (!tiny && skip_button((Rectangle){ speed_btn.x - 38, cy, 34, 30 }, 1)) skip(v, SKIP_SECONDS);

    char vol[32];
    snprintf(vol, sizeof(vol), "Volume %d%%", (int)roundf(video_volume(v) * 100));
    if (!narrow) ui_text_in(F.small, vol, (Rectangle){ bar.x + bar.width - 120, cy, 106, 30 }, 2, (Color){ 255, 255, 255, 160 });

    // seek bar
    Rectangle track = { bar.x + 16, bar.y + 14, bar.width - 32, 4 };
    Rectangle hit = { track.x, track.y - 8, track.width, track.height + 16 };
    bool hover = ui_hover(hit);
    char value[32];
    snprintf(value, sizeof(value), "%.2f", t);
    ui_register("slider", "Seek", value, hit, dur > 0);
    if (dur > 0) {
        if (hover && inp_pressed(MOUSE_BUTTON_LEFT)) A.scrubbing = true;
        if (A.scrubbing) {
            A.scrub_time = fmax(0, fmin(dur, (m.x - track.x) / track.width * dur));
            if (!inp_down(MOUSE_BUTTON_LEFT)) {
                video_seek(v, A.scrub_time);
                A.scrubbing = false;
            }
        }
        if (hover) ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
        float grow = (hover || A.scrubbing) ? 2 : 0;
        Rectangle tr = { track.x, track.y - grow / 2, track.width, track.height + grow };
        ui_rounded(tr, 1.0f, (Color){ 255, 255, 255, 60 });
        float frac = (float)fmin(1, t / dur);
        if (courses_is_stream(video_path(v)) || strstr(video_path(v), "://")) {   // what is read ahead of the playhead
            double until = video_buffered_until(v);
            float bfrac = isinf(until) ? 1 : (float)fmax(frac, fmin(1, until / dur));
            if (bfrac > frac) ui_rounded((Rectangle){ tr.x, tr.y, tr.width * bfrac, tr.height }, 1.0f, (Color){ 255, 255, 255, 70 });
        }
        ui_rounded((Rectangle){ tr.x, tr.y, tr.width * frac, tr.height }, 1.0f, T.accent);
        if (hover || A.scrubbing) ui_circle((Vector2){ tr.x + tr.width * frac, tr.y + tr.height / 2 }, 7, WHITE);
    }

    // over the seek bar (or dragging it): the picture at that time, above the pointer
    if (dur > 0 && (hover || A.scrubbing)) {
        double at_t = A.scrubbing ? A.scrub_time : fmax(0, fmin(dur, (m.x - track.x) / track.width * dur));
        char when[32];
        fmt_clock(at_t, when, sizeof(when));
        Texture2D pt;
        double shown;
        bool pic = video_preview(v, at_t, &pt, &shown);
        float iw = pic ? 160 : 0, ih = pic ? 160.0f * pt.height / pt.width : 0;
        float lw = ui_measure(F.bold, when).x + 20, cw = fmaxf(iw + 8, lw), ch = (pic ? ih + 8 : 0) + 26;
        float cx = fmaxf(bar.x + 8, fminf(bar.x + bar.width - 8 - cw, m.x - cw / 2));
        Rectangle card = { cx, track.y - 14 - ch, cw, ch };
        ui_rrect((Rectangle){ card.x - 1, card.y - 1, card.width + 2, card.height + 2 }, 7, (Color){ 255, 255, 255, 40 });
        ui_rrect(card, 6, (Color){ 20, 20, 24, 235 });
        if (pic) DrawTexturePro(pt, (Rectangle){ 0, 0, (float)pt.width, (float)pt.height },
                                (Rectangle){ card.x + (cw - iw) / 2, card.y + 4, iw, ih }, (Vector2){ 0, 0 }, 0, WHITE);
        ui_text_in(F.bold, when, (Rectangle){ card.x, card.y + ch - 26, cw, 24 }, 1, WHITE);
        char value[64];
        snprintf(value, sizeof(value), pic ? "%s, frame at %.1f" : "%s", when, shown);
        ui_register("item", "seek preview", value, card, true);
    }

    if (A.voice_menu) {
        ui_panel(voice_menu, T.surface_hi, true);
        static const struct { int flag; const char *label, *what; } FILTERS[] = {
            { VOICE_NOISE, "Reduce noise", "Fans, hiss and hum in the background" },
            { VOICE_LEVEL, "Even volume", "Brings up quiet speech, such as questions" },
            { VOICE_CLARITY, "Clearer voice", "Less boom, crisper consonants" },
        };
        for (int i = 0; i < 3; i++) {
            Rectangle it = { voice_menu.x + 14, voice_menu.y + 10 + i * 54, voice_menu.width - 28, 26 };
            bool on = A.voice & FILTERS[i].flag;
            if (ui_checkbox(it, FILTERS[i].label, &on)) app_set_voice(A.voice ^ FILTERS[i].flag);
            ui_text(F.small, FILTERS[i].what, it.x + 28, it.y + 27, T.muted);
        }
    }

    if (A.speed_menu) {
        ui_panel(menu, T.surface_hi, true);
        for (int i = 0; i < NSPEEDS; i++) {
            Rectangle it = { menu.x + 4, menu.y + 4 + i * 28, menu.width - 8, 28 };
            bool current = fabs(video_speed(v) - SPEEDS[i]) < 0.01;
            char label[16];
            speed_label(SPEEDS[i], label, sizeof(label));
            if (current) ui_rounded(it, 0.3f, T.accent_soft);
            else if (ui_hover(it)) ui_rounded(it, 0.3f, T.surface);
            if (current) ui_icon(ICON_CHECK, (Rectangle){ it.x + 6, it.y + 7, 14, 14 }, T.accent);
            ui_text_in(current ? F.bold : F.ui, label, (Rectangle){ it.x + 26, it.y, it.width - 30, it.height }, 0, current ? T.text : T.muted);
            if (ui_hover(it)) ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
            if (ui_clicked(it, label)) {
                app_set_video_speed(v, SPEEDS[i]);
                A.speed_menu = false;
            }
        }
    }
}

// One tab with its toolbar
static void draw_tab_content(Rectangle r, Tab *t) {
    Rectangle tb = { r.x, r.y, r.width, TOOLBAR_H };
    Rectangle view = { r.x, r.y + TOOLBAR_H, r.width, r.height - TOOLBAR_H };
    if (t->kind == TAB_PDF) {
        PdfDoc *d = t->pdf;
        if (!A.find_open || !pane_active) pdf_find(d, "");   // closed: no highlights
        draw_pdf_toolbar(tb, d);
        for (int i = 0; i < A.ntabs; i++)   // Back, in the toolbar, may have changed what is shown
            if (A.tabs[i].kind == TAB_PDF && A.tabs[i].pdf == d && (i == A.active || A.tabs[i].beside)) {
                draw_pdf(view, d);
                break;
            }
    } else if (t->kind == TAB_LOADING) {
        draw_loading(tb, view, t->pending);
    } else if (t->kind == TAB_COURSE) {   // the course's page brings its own header
        int i = course_index(t->course->id);
        if (i >= 0 && CO.open != i) courses_open(i, !t->course->quiet);   // its recordings and files, as saved
        t->course->quiet = false;
        draw_course_tab(r, t->course);
    } else {
        // the open menus and the seek bar being dragged are the active side's
        bool scrubbing = A.scrubbing, speed = A.speed_menu, voice = A.voice_menu;
        if (!pane_active) A.scrubbing = A.speed_menu = A.voice_menu = false;
        draw_video_toolbar(tb, t);
        draw_video(view, t);
        if (!pane_active) A.scrubbing = scrubbing, A.speed_menu = speed, A.voice_menu = voice;
    }
}

#define PANE_GAP 8.0f
#define PANE_LEAST(w) fminf(340, ((w) - PANE_GAP) / 2)   // no side gets too narrow for its controls

// The bar between the two sides: dragged, it shares the width out; a double click makes them equal
static void pane_divider(Rectangle r, Rectangle bar) {
    static bool dragging;
    static double last_press;
    Rectangle hit = { bar.x - 3, bar.y, bar.width + 6, bar.height };
    char value[16];
    snprintf(value, sizeof(value), "%.3f", A.pane_split);
    ui_register("item", "Resize the two sides", value, hit, true);
    bool hover = ui_hover(hit);
    if (hover && inp_pressed(MOUSE_BUTTON_LEFT)) {
        dragging = GetTime() - last_press >= plat_double_click_interval();
        if (!dragging) A.pane_split = PANE_SPLIT;
        last_press = GetTime();
    }
    if (dragging) {
        float least = (PANE_LEAST(r.width) + bar.width / 2) / r.width;
        A.pane_split = fmaxf(least, fminf(1 - least, (inp_mouse().x - r.x) / r.width));
    }
    if (dragging && !inp_down(MOUSE_BUTTON_LEFT)) {
        dragging = false;
        app_save_settings();
    }
    if (hover || dragging) ui_set_cursor(MOUSE_CURSOR_RESIZE_EW);
    DrawRectangleRec(bar, T.sidebar);
    DrawRectangleRec((Rectangle){ bar.x + bar.width / 2 - 1, bar.y + bar.height / 2 - 16, 2, 32 }, hover || dragging ? T.accent : T.border);
}

static void draw_library_view(Rectangle r) {
    if (!app_active_tab()) {
        draw_empty_state(r);
        return;
    }
    float y = r.y;
    bool tabbar = A.sidebar_open || A.ntabs > 1;   // minimal mode hides a lone tab
    if (tabbar) {
        draw_tabs((Rectangle){ r.x, y, r.width, TABBAR_H });
        y += TABBAR_H;
    }
    settle_panes();
    Rectangle all = { r.x, y, r.width, r.y + r.height - y };
    if (!app_active_tab()) {   // the last tab may have been closed
        draw_empty_state(all);
        return;
    }
    if (app_beside_tab()) {
        const float gap = PANE_GAP, least = PANE_LEAST(all.width);
        float lw = floorf(fmaxf(least, fminf(all.width - gap - least, all.width * A.pane_split - gap / 2)));
        Rectangle side[2] = { { all.x, y, lw, all.height }, { all.x + lw + gap, y, all.width - lw - gap, all.height } };
        // a press on the other side first takes the keyboard there (not one on a menu that reaches over it)
        if (inp_pressed(MOUSE_BUTTON_LEFT) && ui_hover(side[!A.beside_left]) && !A.speed_menu && !A.voice_menu && !A.popup_title[0])
            focus_other_pane();
        Rectangle there = side[!A.beside_left], here = side[A.beside_left];
        pane_active = false;
        draw_tab_content(there, app_beside_tab());
        pane_active = true;
        pane_divider(all, (Rectangle){ all.x + lw, y, gap, all.height });
        if (app_active_tab()) draw_tab_content(here, app_active_tab());
        DrawRectangleRec((Rectangle){ here.x, here.y, here.width, 1 }, T.accent);
    } else {
        draw_tab_content(all, app_active_tab());
    }

    // a tab dragged over the view: where it would go
    for (int i = 0; i < A.ntabs; i++) {
        if (!A.tabs[i].dragged || A.ntabs < 2 || !below_bar((Rectangle){ r.x, r.y, r.width, TABBAR_H })) continue;
        bool left = inp_mouse().x < r.x + r.width / 2;
        Rectangle half = { all.x + (left ? 0 : all.width / 2) + 8, all.y + 8, all.width / 2 - 16, all.height - 16 };
        ui_rounded(half, 0.03f, (Color){ T.accent.r, T.accent.g, T.accent.b, 50 });
        ui_rounded_lines(half, 0.03f, 2, T.accent);
        Rectangle label = { half.x + half.width / 2 - 90, half.y + half.height / 2 - 18, 180, 36 };
        ui_rounded(label, 0.5f, T.panel);
        ui_text_in(F.bold, left ? "Show on the left" : "Show on the right", label, 1, T.text);
    }
}

/* ================================================================ new transcription view */

static float field_label(const char *label, float x, float y) {
    ui_text(F.small, label, x, y, T.muted);
    return y + 18;
}

static void draw_video_list(Rectangle box) {
    ui_rounded(box, 0.06f, T.surface);
    ui_rounded_lines(box, 0.06f, 1, T.border);
    if (A.nvideos == 0) {
        ui_text_in(F.ui, "Drop lecture videos here", (Rectangle){ box.x, box.y + box.height / 2 - 20, box.width, 20 }, 1, T.muted);
        ui_text_in(F.small, "or use Add videos below", (Rectangle){ box.x, box.y + box.height / 2 + 2, box.width, 18 }, 1, T.faint);
        return;
    }
    const float ih = 28;
    float content = A.nvideos * ih + 8;
    if (ui_hover(box)) A.videos_scroll -= inp_scroll().y;
    A.videos_scroll = fmaxf(0, fminf(A.videos_scroll, content - box.height));
    if (content <= box.height) A.videos_scroll = 0;

    int remove = -1;
    ui_clip((Rectangle){ box.x, box.y + 1, box.width, box.height - 2 });
    for (int i = 0; i < A.nvideos; i++) {
        Rectangle it = { box.x + 4, box.y + 4 + i * ih - A.videos_scroll, box.width - 8, ih };
        if (it.y + it.height < box.y || it.y > box.y + box.height) continue;
        bool hover = ui_hover(it) && ui_hover(box);
        if (hover) {
            ui_rounded(it, 0.3f, T.surface_hi);
            ui_tooltip(A.videos[i]);
        }
        bool notes = app_is_notes(A.videos[i]);
        char name[PATH_LEN];
        snprintf(name, sizeof(name), "%s", base_name(A.videos[i]));
        if (notes) name[strlen(name) - 4] = '\0';
        float right = it.width - 60;
        if (notes && !hover) {
            ui_text_in(F.small, "notes ready", (Rectangle){ it.x + it.width - 90, it.y, 82, it.height }, 2, T.success);
            right -= 40;
        }
        ui_icon(notes ? ICON_DOC : ICON_PLAY, (Rectangle){ it.x + 8, it.y + 8, 12, 12 }, T.teal);
        ui_text_in(F.ui, name, (Rectangle){ it.x + 28, it.y, right, it.height }, 0, T.text);
        if (hover && ui_icon_button((Rectangle){ it.x + it.width - 26, it.y + 3, 22, 22 }, ICON_X, "Remove", !A.run.running))
            remove = i;
    }
    ui_unclip();
    if (remove >= 0) drop_video(remove);
}

static void draw_form(Rectangle c) {
    float x = c.x, w = c.width, y = c.y;
    bool busy = A.run.running;

    y = field_label("Course name", x, y);
    ui_textfield((Rectangle){ x, y, w, 32 }, A.course, sizeof(A.course), "e.g. Distributed Systems");
    y += 42;

    char lbl[64];
    int coming = courses_transcribe_pending();
    if (coming) snprintf(lbl, sizeof(lbl), "Lectures (%d, %d on the way)", A.nvideos, coming);
    else snprintf(lbl, sizeof(lbl), "Lectures (%d)", A.nvideos);
    if (coming) {
        float sw = ui_measure(F.small, "Stop them").x;
        Rectangle b = { x + w - sw, y - 3, sw, 20 };
        ui_text(F.small, "Stop them", b.x, y, ui_hover(b) ? T.text : T.accent_hi);
        if (ui_hover(b)) ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
        if (ui_clicked(b, "Stop them")) {
            courses_stop_all(A.course);
            A.start_waiting = false;
        }
    }
    y = field_label(lbl, x, y);
    bool preview = !A.opt_document || c.height > 540 + 56 + 54;   // it gives its place to the document's name
    float list_h = fmaxf(54, fminf(110, c.height - 540 - (A.opt_document ? 56 : 0) + (preview ? 0 : 62)));   // the rest of the form takes 540: a short window keeps its Start button
    draw_video_list((Rectangle){ x, y, w, list_h });
    y += list_h + 6;
    if (ui_button((Rectangle){ x, y, 126, 30 }, "Add videos...", BTN_SECONDARY, ICON_PLUS) && !plat_dialog_busy())
        plat_dialog_open(DLG_VIDEOS, "Select lecture videos", TAG_VIDEOS);
    if (A.nvideos && !busy && ui_button((Rectangle){ x + 130, y, 56, 30 }, "Clear", BTN_GHOST, ICON_NONE)) A.nvideos = 0;
    float dw = ui_measure(F.ui, "One document").x + 34;
    Rectangle od = { x + w - dw, y + 2, dw, 26 };
    ui_checkbox(od, "One document", &A.opt_document);
    if (ui_hover(od)) ui_tooltip("Besides the notes of each lecture: a single PDF of them all, with chapters by topic");
    y += A.opt_document ? 36 : 42;
    if (A.opt_document) {
        char outline[PATH_LEN + 256];
        bool there = app_doc_outline(outline, sizeof(outline));
        ui_textfield((Rectangle){ x, y, there ? w - 40 : w, 32 }, A.doc_name, sizeof(A.doc_name), "Name of the document");
        if (there && ui_icon_button((Rectangle){ x + w - 32, y + 1, 30, 30 }, ICON_LIST, "Edit the chapters (a text file)", true)) plat_open(outline);
        ui_text_in(F.small, !there ? "A new PDF, with chapters by topic" : A.nvideos || coming ? "It exists: these lectures are added to it"
                   : "It exists: Start builds it again from its chapters", (Rectangle){ x, y + 34, w, 18 }, 0, T.muted);
        y += 62;
    }

    if (CO.open >= 0 && !strcmp(A.course, CO.courses[CO.open].name) && CO.nmaterials) {   // which of its PDFs
        char dir[PATH_LEN], use[64];
        courses_slides_dir(A.course, dir, sizeof(dir));
        int used = 0, pdfs = 0;
        for (int i = 0; i < CO.nmaterials; i++) {
            pdfs += ends_with_ci(CO.materials[i].file, ".pdf");
            used += courses_is_slides(&CO.materials[i]);
        }
        if (pdfs && !strcmp(dir, A.slides)) {
            snprintf(use, sizeof(use), "%d of %d PDFs - choose", used, pdfs);
            float uw = ui_measure(F.small, use).x;
            Rectangle b = { x + w - 40 - uw, y - 3, uw, 20 };
            ui_text(F.small, use, b.x, y, ui_hover(b) ? T.text : T.accent_hi);
            if (ui_hover(b)) {
                ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
                ui_tooltip("Choose which PDFs of the course are slides");
            }
            if (ui_clicked(b, "Choose the slides")) courses_show_materials();
        }
    }
    y = field_label("Slides folder (optional)", x, y);
    A.slides_rect = (Rectangle){ x, y, w - 40, 32 };
    ui_textfield(A.slides_rect, A.slides, sizeof(A.slides), "Folder with the course slide PDFs");
    if (ui_icon_button((Rectangle){ x + w - 32, y + 1, 30, 30 }, ICON_FOLDER, "Choose slides folder", !plat_dialog_busy()))
        plat_dialog_open(DLG_FOLDER, "Choose the folder with the course slides", TAG_SLIDES);
    y += 42;

    y = field_label("Output folder", x, y);
    A.output_rect = (Rectangle){ x, y, w - 40, 32 };
    ui_textfield(A.output_rect, A.output, sizeof(A.output), "Where the PDFs are written");
    if (ui_icon_button((Rectangle){ x + w - 32, y + 1, 30, 30 }, ICON_FOLDER, "Choose output folder", !plat_dialog_busy()))
        plat_dialog_open(DLG_FOLDER, "Choose the output folder", TAG_OUTPUT);
    y += 42;

    y = field_label("Options", x, y);
    float half = w / 2;
    Rectangle fr = { x, y, half - 8, 26 };
    ui_checkbox(fr, "Force rebuild", &A.opt_force);
    if (ui_hover(fr)) ui_tooltip("Does every step again, transcription included, even where the results are up to date");
    Rectangle fl = { x + half, y, half, 26 };
    ui_checkbox(fl, "Rebuild LaTeX only", &A.opt_force_latex);
    if (ui_hover(fl)) ui_tooltip("Writes the notes again from the transcript there is, without the recording");
    y += 28;
    Rectangle sk = { x, y, half - 8, 26 }, sq = { x + half, y, half, 26 };
    ui_checkbox(sk, "Skip LaTeX", &A.opt_skip_latex);
    if (ui_hover(sk)) ui_tooltip("Only the transcript and its slides: no notes, no PDF, and the AI does not write anything");
    ui_checkbox(sq, "Sequential", &A.opt_sequential);
    if (ui_hover(sq)) ui_tooltip("One lecture at a time, from start to end. Slower, but lighter on the computer");
    y += 28;
    Rectangle dn = { x, y, w, 26 };
    ui_checkbox(dn, "Reduce background noise", &A.opt_denoise);
    if (ui_hover(dn)) ui_tooltip("Before transcribing. Helps with a loud hiss or fan; leave it off for clean recordings");
    y += 36;

    y = field_label("electra command", x, y);
    ui_textfield((Rectangle){ x, y, w, 32 }, A.electra, sizeof(A.electra), "electra");
    y += 42;

    // Command preview, wrapped by width
    static char cmd[65536];   // 64 lectures with long paths
    app_command_preview(cmd, sizeof(cmd));
    Rectangle pv = { x, y, w, 50 };
    if (preview) {
        ui_rounded(pv, 0.15f, T.page_bg);
        float lh = F.mono.size + 3, ty = pv.y + 7;
        const char *p = cmd;
        for (int line = 0; line < 2 && *p; line++) {
            char row[1024];
            int n = 0;
            while (p[n] && n < (int)sizeof(row) - 4) {
                memcpy(row, p, n + 1);
                row[n + 1] = '\0';
                if (ui_measure(F.mono, row).x > pv.width - 20) break;
                n++;
            }
            snprintf(row, sizeof(row), "%.*s%s", n, p, (line == 1 && p[n]) ? "..." : "");
            ui_text(F.mono, row, pv.x + 10, ty, T.muted);
            p += n;
            ty += lh;
        }
    }
    if (preview && ui_hover(pv)) {
        ui_tooltip("Click to copy the command");
        ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
    }
    if (preview && ui_clicked(pv, "Copy command")) {
        SetClipboardText(cmd);
        toast(false, "Command copied to the clipboard", NULL);
    }
    if (preview) y += 62;

    if (!busy && A.start_waiting) {
        snprintf(lbl, sizeof(lbl), coming == 1 ? "Starts when %d recording is here" : "Starts when %d recordings are here", coming);
        Rectangle b = { x, y, w, 38 };
        if (ui_button(b, lbl, BTN_SECONDARY, ICON_X)) A.start_waiting = false;
        if (ui_hover(b)) ui_tooltip("Click not to start by itself");
    } else if (!busy) {
        bool only_doc = A.opt_document && !coming;
        for (int i = 0; i < A.nvideos; i++) only_doc &= app_is_notes(A.videos[i]);
        if (ui_button((Rectangle){ x, y, w, 38 }, only_doc ? "Make the document" : "Start transcription", BTN_PRIMARY, ICON_PLAY)) request_start();
    } else if (ui_button((Rectangle){ x, y, w, 38 }, A.run.cancelled ? "Cancelling..." : "Cancel", BTN_DANGER, ICON_STOP)) {
        runner_cancel(&A.run);
    }
    y += 46;
    if (A.form_error[0]) ui_text(F.small, A.form_error, x, y, T.danger);
}

static const char *STAGE_NAMES[RUN_STAGES] = { "Audio", "Whisper", "Prompt", "LaTeX", "PDF" };
static const char *DOC_STAGES[RUN_STAGES] = { "Reading the notes", "Chapters", "Chapters", "Document", "PDF" };

static void draw_card(Rectangle r, RunVideo *v) {
    ui_panel(r, T.panel, true);
    Vector2 ic = { r.x + 22, r.y + r.height / 2 };
    if (v->status == RV_RUNNING) ui_spinner(ic, 8, T.accent);
    else if (v->status == RV_DONE) ui_icon(ICON_CHECK, (Rectangle){ ic.x - 9, ic.y - 9, 18, 18 }, T.success);
    else if (v->status == RV_FAILED) ui_icon(ICON_X, (Rectangle){ ic.x - 9, ic.y - 9, 18, 18 }, T.danger);
    else ui_ring(ic, 7.5f, 1.5f, T.faint);

    float right = r.x + r.width - 12;
    char pdf[PATH_LEN];
    snprintf(pdf, sizeof(pdf), "%s/%s.pdf", A.run.out_dir, v->base);
    if (v->status == RV_DONE && FileExists(pdf)) {
        right -= 70;
        if (ui_button((Rectangle){ right, r.y + (r.height - 28) / 2, 70, 28 }, "Open", BTN_SECONDARY, ICON_NONE))
            app_open_for(A.run_course, pdf, -1, -1);
        right -= 12;
        char outline[PATH_LEN + 1200];
        snprintf(outline, sizeof(outline), "%s/generated/books/%s/outline.txt", A.run.out_dir, v->base);
        if (v->document && FileExists(outline)) {
            Rectangle b = { right - 84, r.y + (r.height - 28) / 2, 84, 28 };
            if (ui_hover(b)) ui_tooltip("Edit its chapters (a text file); then Make the document builds it again");
            if (ui_button(b, "Chapters", BTN_SECONDARY, ICON_NONE) && !A.run.running) {
                plat_open(outline);
                A.opt_document = true;
                snprintf(A.doc_name, sizeof(A.doc_name), "%s", v->base);
                snprintf(A.output, sizeof(A.output), "%s", A.run.out_dir);
            }
            right -= 96;
        }
    }

    // stage segments
    float seg_w = 22, gap = 4, bar_w = RUN_STAGES * seg_w + (RUN_STAGES - 1) * gap;
    float bx = right - bar_w, by = r.y + r.height / 2 - 2;
    for (int s = 0; s < RUN_STAGES; s++) {
        Rectangle sr = { bx + s * (seg_w + gap), by, seg_w, 4 };
        Color c = T.surface_hi;
        if (v->status == RV_DONE || s < v->stage - 1) c = v->status == RV_FAILED ? T.danger : T.success;
        else if (s == v->stage - 1) c = v->status == RV_FAILED ? T.danger : T.accent;
        if (v->status == RV_RUNNING && s == v->stage - 1) {
            float a = 0.55f + 0.45f * sinf((float)GetTime() * 5);
            c = ColorAlpha(T.accent, a);
        }
        ui_rounded(sr, 1.0f, c);
        if (ui_hover((Rectangle){ sr.x, r.y, sr.width, r.height })) ui_tooltip(v->document ? DOC_STAGES[s] : STAGE_NAMES[s]);
    }

    float tx = r.x + 42, tw = bx - 16 - tx;
    ui_text_in(F.bold, v->base, (Rectangle){ tx, r.y + 9, tw, 18 }, 0, T.text);
    ui_text_in(F.small, v->label, (Rectangle){ tx, r.y + 29, tw, 16 }, 0, v->status == RV_FAILED ? T.danger : T.muted);
}

static void draw_log(Rectangle r) {
    ui_rounded(r, 0.02f, T.page_bg);
    ui_rounded_lines(r, 0.02f, 1, T.border);
    int n = runner_line_count(&A.run);
    float lh = F.mono.size + 4;
    Rectangle in = inset(r, 10);
    float content = n * lh;
    float max_scroll = fmaxf(0, content - in.height);
    if (ui_hover(r)) {
        float dy = inp_scroll().y;
        if (dy != 0) {
            A.log_scroll -= dy;
            A.log_follow = A.log_scroll >= max_scroll - 1;
        }
    }
    if (A.log_follow) A.log_scroll = max_scroll;
    A.log_scroll = fmaxf(0, fminf(A.log_scroll, max_scroll));
    if (A.log_scroll >= max_scroll - 1) A.log_follow = true;

    if (n == 0) {
        ui_text_in(F.small, "electra output will appear here", in, 1, T.faint);
        return;
    }
    ui_clip(in);
    int first = (int)(A.log_scroll / lh);
    for (int i = first; i < n; i++) {
        float y = in.y + i * lh - A.log_scroll;
        if (y > in.y + in.height) break;
        const char *line = runner_line(&A.run, i);
        Color c = T.muted;
        if (strstr(line, "Error") || strstr(line, "error:") || strstr(line, "failed")) c = T.danger;
        else if (strstr(line, "Warning") || strstr(line, "repair")) c = T.warn;
        else if (strstr(line, ">>>") || strstr(line, "Successfully")) c = T.text;
        ui_text(F.mono, line, in.x, y, c);
    }
    ui_unclip();
}

static void draw_progress(Rectangle c) {
    Runner *run = &A.run;
    char buf[256], clock[32];

    ui_text(F.bold, "Progress", c.x, c.y + 4, T.text);
    if (run->started) {
        double elapsed = (run->running ? GetTime() : run->t_end) - run->t_start;
        fmt_clock(elapsed, clock, sizeof(clock));
        const char *state = run->running ? (run->cancelled ? "Cancelling" : "Running")
                            : run->cancelled ? "Cancelled" : (run->exit_code == 0 && !runner_count(run, RV_FAILED)) ? "Finished" : "Failed";
        Color sc = run->running ? T.accent : (!strcmp(state, "Finished") ? T.success : T.danger);
        snprintf(buf, sizeof(buf), "%s  %s", state, clock);
        float tw = ui_measure(F.small, buf).x;
        Rectangle chip = { c.x + c.width - tw - 22, c.y, tw + 22, 24 };
        ui_rounded(chip, 1.0f, ColorAlpha(sc, 0.16f));
        ui_text_in(F.small, buf, chip, 1, sc);
    }
    float y = c.y + 34;

    if (!run->started) {
        Rectangle box = { c.x, y, c.width, 150 };
        ui_panel(box, T.panel, true);
        ui_text_in(F.ui, "No transcription running", (Rectangle){ box.x, box.y + 22, box.width, 20 }, 1, T.text);
        ui_text_in(F.small, "Fill in the form and press Start. electra runs these steps for every video:",
                   (Rectangle){ box.x + 16, box.y + 46, box.width - 32, 18 }, 1, T.muted);
        float total = 0;
        for (int s = 0; s < RUN_STAGES; s++) total += ui_measure(F.small, STAGE_NAMES[s]).x + 24 + (s ? 22 : 0);
        float x = box.x + (box.width - total) / 2;
        for (int s = 0; s < RUN_STAGES; s++) {
            if (s) {
                ui_text(F.small, "->", x + 4, box.y + 92, T.faint);
                x += 22;
            }
            float tw = ui_measure(F.small, STAGE_NAMES[s]).x + 24;
            Rectangle chip = { x, box.y + 86, tw, 26 };
            ui_rounded(chip, 1.0f, T.surface);
            ui_text_in(F.small, STAGE_NAMES[s], chip, 1, T.text);
            x += tw;
        }
        y += 166;
    } else {
        const float ch = 56, gap = 8;
        float content = run->nvideos * (ch + gap);
        float avail = fminf(content, (c.y + c.height - y) * 0.45f);
        Rectangle area = { c.x, y, c.width, avail };
        if (ui_hover(area)) A.cards_scroll -= inp_scroll().y;
        A.cards_scroll = fmaxf(0, fminf(A.cards_scroll, content - avail));
        ui_clip((Rectangle){ area.x - 2, area.y, area.width + 4, area.height });
        for (int i = 0; i < run->nvideos; i++) {
            Rectangle card = { c.x, y + i * (ch + gap) - A.cards_scroll, c.width, ch };
            if (card.y + card.height < area.y || card.y > area.y + area.height) continue;
            draw_card(card, &run->videos[i]);
        }
        ui_unclip();
        y += avail + 14;
    }

    ui_text(F.bold, "Log", c.x, y + 4, T.text);
    if (runner_line_count(run) &&
        ui_icon_button((Rectangle){ c.x + c.width - 28, y, 28, 28 }, ICON_COPY, "Copy log", true)) {
        size_t cap = 1 << 20, len = 0;
        char *all = malloc(cap);
        all[0] = '\0';
        for (int i = 0; i < runner_line_count(run); i++) {
            const char *l = runner_line(run, i);
            size_t ln = strlen(l);
            if (len + ln + 2 >= cap) break;
            memcpy(all + len, l, ln);
            len += ln;
            all[len++] = '\n';
            all[len] = '\0';
        }
        SetClipboardText(all);
        free(all);
        toast(false, "Log copied to the clipboard", NULL);
    }
    y += 34;
    draw_log((Rectangle){ c.x, y, c.width, c.y + c.height - y });
}

// The app's own electra needs LaTeX and the speech model, downloaded once: a bar over the form
// offers it, then shows how far it is. Returns the height it takes, 0 when there is nothing to do.
static float draw_setup(Rectangle r) {
    int st = setup_state();
    if (strcmp(setup_electra(A.electra), setup_bundled()) != 0) return 0;   // another electra is chosen
    if (st != SETUP_NEEDED && st != SETUP_RUNNING && st != SETUP_FAILED) return 0;
    char title[600], what[512];
    setup_message(what, sizeof(what));
    if (st == SETUP_NEEDED) {
        snprintf(title, sizeof(title), "One download before the first transcription (%d MB)", setup_missing_mb());
        snprintf(what, sizeof(what), "LaTeX and the speech model, kept in ~/Library/eLecTra. No password needed.");
    } else {
        snprintf(title, sizeof(title), st == SETUP_RUNNING ? "Getting ready to transcribe" : "The download did not finish");
    }
    ui_rounded(r, 0.18f, T.surface);
    float bw = st == SETUP_RUNNING ? 0 : 130;
    ui_text_in(F.bold, title, (Rectangle){ r.x + 16, r.y + 10, r.width - bw - 48, 22 }, 0, T.text);
    ui_text_in(F.small, what, (Rectangle){ r.x + 16, r.y + 33, r.width - bw - 48, 20 }, 0, st == SETUP_FAILED ? T.danger : T.muted);
    if (st == SETUP_RUNNING) {
        Rectangle bar = { r.x + 16, r.y + r.height - 7, r.width - 32, 3 };
        ui_rounded(bar, 1, T.border);
        ui_rounded((Rectangle){ bar.x, bar.y, bar.width * (float)setup_progress(), bar.height }, 1, T.accent);
    } else if (ui_button((Rectangle){ r.x + r.width - bw - 16, r.y + 15, bw, 34 }, st == SETUP_FAILED ? "Try again" : "Download", BTN_PRIMARY, ICON_DOWNLOAD)) {
        setup_start();
    }
    return r.height + 16;
}

// The tool that writes the notes: which model, at what effort, and how much of its limits is left.
// Asked again when the view opens, after a job, when the tool changes and every few minutes.
static Rectangle writer_btn[3];   // the two menu buttons as drawn this frame (1 model, 2 effort)

static const char *effort_title(const char *e) {
    static const char *names[][2] = { { "none", "None" }, { "low", "Low" }, { "medium", "Medium" }, { "high", "High" },
                                      { "xhigh", "Extra high" }, { "max", "Max" } };
    for (int i = 0; i < 6; i++) if (!strcmp(names[i][0], e)) return names[i][1];
    return e;
}

static void menu_button(Rectangle r, int menu, const char *label, const char *value, bool enabled) {
    bool hover = enabled && ui_hover(r);
    ui_rounded(r, 0.25f, hover || A.writer_menu == menu ? T.surface_hi : T.surface);
    ui_rounded_lines(r, 0.25f, 1, T.border);
    float lw = ui_measure(F.small, label).x;
    ui_text_in(F.small, label, (Rectangle){ r.x + 10, r.y, lw + 4, r.height }, 0, T.muted);
    ui_text_in(F.ui, value, (Rectangle){ r.x + 18 + lw, r.y, r.width - lw - 42, r.height }, 0, enabled ? T.text : T.faint);
    if (enabled) ui_icon(ICON_DOWN, (Rectangle){ r.x + r.width - 21, r.y + (r.height - 12) / 2, 12, 12 }, T.muted);
    writer_btn[menu] = r;
    if (hover) ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
    char name[64];
    snprintf(name, sizeof(name), "Writer: %s", label);
    if (enabled && ui_clicked(r, name)) A.writer_menu = A.writer_menu == menu ? 0 : menu;
}

static void ask_llm(void) { llm_ask(setup_electra(A.electra), CFG.llm_cli); }

static float draw_writer(Rectangle c) {
    const LlmInfo *in = llm_info(CFG.llm_cli);
    bool options = llm_has_options(CFG.llm_cli);
    static bool was_running;
    static double tried;   // an electra that cannot tell is not asked over and over
    double at = llm_asked_at(CFG.llm_cli);
    bool due = at < 0 || GetTime() - at > 300 || (was_running && !A.run.running);
    static char tried_cli[32];
    if (options && due && !llm_asking() && (strcmp(tried_cli, CFG.llm_cli) != 0 || GetTime() - tried > 20 || (was_running && !A.run.running))) {
        snprintf(tried_cli, sizeof(tried_cli), "%s", CFG.llm_cli);
        tried = GetTime();
        ask_llm();
    }
    was_running = A.run.running;

    ui_text(F.bold, "Notes writer", c.x, c.y + 4, T.text);
    float rx = c.x + c.width;
    if (options) {
        rx -= 28;
        if (llm_asking()) ui_spinner((Vector2){ rx + 14, c.y + 13 }, 6, T.accent);
        else if (ui_icon_button((Rectangle){ rx, c.y - 1, 28, 28 }, ICON_REFRESH, "Read the usage again", true)) ask_llm();
        rx -= 6;
    }
    Rectangle tool = { rx - 150, c.y, 150, 26 };
    ui_text_in(F.ui, config_llm_title(&CFG), tool, 2, CFG.llm_cli[0] ? T.muted : T.warn);
    if (ui_hover(tool)) {
        ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
        ui_tooltip("Choose the tool in Settings");
    }
    if (ui_clicked(tool, "Writer: tool")) A.view = VIEW_SETTINGS;
    if (!options) {
        A.writer_menu = 0;
        return 40;
    }

    const LlmModel *m = llm_model(in, CFG.llm_model);
    char model[96], effort[48];
    snprintf(model, sizeof(model), "%s", m ? m->title : CFG.llm_model[0] ? CFG.llm_model : "Default");
    bool own = !CFG.llm_model[0] || !strcmp(CFG.llm_model, in->def_model);   // the tool's own effort is for its own model
    if (CFG.llm_effort[0]) snprintf(effort, sizeof(effort), "%s", effort_title(CFG.llm_effort));
    else if (m && !m->efforts[0]) snprintf(effort, sizeof(effort), "Not adjustable");
    else snprintf(effort, sizeof(effort), "%s", own && in->def_effort[0] ? effort_title(in->def_effort) : "Default");
    float y = c.y + 34, w = (c.width - 10) / 2;
    menu_button((Rectangle){ c.x, y, w, 32 }, 1, "Model", model, in->nmodels > 0);
    menu_button((Rectangle){ c.x + w + 10, y, w, 32 }, 2, "Effort", effort, m && m->efforts[0]);
    y += 42;

    int shown = 0;
    for (int i = 0; i < in->nusage && shown < 4; i++) {
        const LlmUsage *u = &in->usage[i];
        if (u->group[0] && m && m->group[0] && strcmp(u->group, m->group) != 0) continue;   // other models' limits
        char what[128], value[16];
        snprintf(what, sizeof(what), u->reset[0] ? "%d%% left, resets %s" : "%d%% left", u->left, u->reset);
        Color col = u->left < 10 ? T.danger : u->left < 25 ? T.warn : T.accent;
        float tw = ui_measure(F.small, what).x;
        ui_text_in(F.small, u->name, (Rectangle){ c.x, y, 74, 18 }, 0, T.muted);
        Rectangle bar = { c.x + 80, y + 7, fmaxf(20, c.width - 80 - tw - 12), 4 };
        ui_rounded(bar, 1, T.border);
        if (u->left > 0) ui_rounded((Rectangle){ bar.x, bar.y, fmaxf(4, bar.width * u->left / 100), bar.height }, 1, col);
        ui_text(F.small, what, c.x + c.width - tw, y + 3, u->left < 25 ? col : T.muted);
        char name[64];
        snprintf(name, sizeof(name), "usage:%s", u->name);
        snprintf(value, sizeof(value), "%d", u->left);
        ui_register("item", name, value, (Rectangle){ c.x, y, c.width, 18 }, true);
        y += 21;
        shown++;
    }
    if (!shown) {
        ui_text_in(F.small, at < 0 || llm_asking() ? "Reading the usage..." : "The usage is not available", (Rectangle){ c.x, y, c.width, 18 }, 0, T.faint);
        y += 21;
    }
    return y - c.y + 14;
}

// The open menu of the notes writer, over the rest of the view
static void draw_writer_menu(void) {
    if (!A.writer_menu) return;
    const LlmInfo *in = llm_info(CFG.llm_cli);
    const LlmModel *m = llm_model(in, CFG.llm_model);
    struct { char id[64], title[96]; } items[LLM_MAX_MODELS + 1] = { 0 };
    int n = 0;
    bool models = A.writer_menu == 1;
    // the tool's own choice, by name when it is known
    const LlmModel *dm = llm_model(in, "");
    bool own = !CFG.llm_model[0] || !strcmp(CFG.llm_model, in->def_model);
    const char *is = models ? (dm ? dm->title : "") : own && in->def_effort[0] ? effort_title(in->def_effort) : "";
    snprintf(items[n++].title, sizeof(items[0].title), is[0] ? "Default (%s)" : "Default", is);
    if (models) {
        for (int i = 0; i < in->nmodels; i++, n++) {
            snprintf(items[n].id, sizeof(items[n].id), "%s", in->models[i].id);
            snprintf(items[n].title, sizeof(items[n].title), "%s", in->models[i].title);
        }
    } else if (m) {
        for (const char *p = m->efforts; *p && n < 8; n++) {
            int len = (int)strcspn(p, ",");
            snprintf(items[n].id, sizeof(items[n].id), "%.*s", len, p);
            snprintf(items[n].title, sizeof(items[n].title), "%s", effort_title(items[n].id));
            p += len + (p[len] == ',');
        }
    }
    Rectangle b = writer_btn[A.writer_menu], menu = { b.x, b.y + b.height + 4, b.width, n * 28 + 8 };
    if ((inp_pressed(MOUSE_BUTTON_LEFT) && !ui_hover(menu) && !ui_hover(b)) || inp_key_pressed(KEY_ESCAPE)) {
        A.writer_menu = 0;
        return;
    }
    char *chosen = models ? CFG.llm_model : CFG.llm_effort;
    ui_panel(menu, T.surface_hi, true);
    for (int i = 0; i < n; i++) {
        Rectangle it = { menu.x + 4, menu.y + 4 + i * 28, menu.width - 8, 28 };
        bool current = !strcmp(chosen, items[i].id);
        if (current) ui_rounded(it, 0.3f, T.accent_soft);
        else if (ui_hover(it)) ui_rounded(it, 0.3f, T.surface);
        if (current) ui_icon(ICON_CHECK, (Rectangle){ it.x + 6, it.y + 7, 14, 14 }, T.accent);
        ui_text_in(current ? F.bold : F.ui, items[i].title, (Rectangle){ it.x + 26, it.y, it.width - 30, it.height }, 0, current ? T.text : T.muted);
        if (ui_hover(it)) ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
        char name[128];
        snprintf(name, sizeof(name), "%s: %s", models ? "Model" : "Effort", i ? items[i].title : "Default");
        if (!ui_clicked(it, name)) continue;
        if (models) {
            snprintf(CFG.llm_model, sizeof(CFG.llm_model), "%s", items[i].id);
            const LlmModel *now = llm_model(in, CFG.llm_model);
            if (!now || !llm_effort_ok(now, CFG.llm_effort)) CFG.llm_effort[0] = '\0';   // a level this model lacks
        } else {
            snprintf(CFG.llm_effort, sizeof(CFG.llm_effort), "%s", items[i].id);
        }
        app_save_config();
        A.writer_menu = 0;
    }
}

static void draw_new_view(Rectangle r) {
    DrawRectangleRec(r, T.bg);
    float pad = 28, tx = r.x + pad;
    if (!A.sidebar_open) {
        if (ui_icon_button((Rectangle){ r.x + 14, r.y + 20, 30, 30 }, ICON_SIDEBAR, "Show sidebar (Cmd+\\)", true)) app_set_sidebar(true);
        tx += 30;
    }
    ui_text(F.title, "New transcription", tx, r.y + 22, T.text);
    ui_text(F.ui, "Runs electra in the background: audio, Whisper transcript, slide matching, LaTeX and PDF.",
            r.x + pad, r.y + 50, T.muted);
    float top = r.y + 88;
    top += draw_setup((Rectangle){ r.x + pad, top - 4, r.width - 2 * pad, 64 });
    float form_w = fminf(420, (r.width - 3 * pad) * 0.45f);
    draw_form((Rectangle){ r.x + pad, top, form_w, r.height - (top - r.y) - pad });
    float px = r.x + pad + form_w + pad;
    float pw = r.x + r.width - pad - px, wh = draw_writer((Rectangle){ px, top - 4, pw, 0 });
    draw_progress((Rectangle){ px, top - 4 + wh, pw, r.height - (top - r.y) - pad + 4 - wh });
    draw_writer_menu();
}

/* ================================================================ status bar & toast */

static void draw_statusbar(Rectangle r) {
    DrawRectangleRec(r, T.sidebar);
    DrawRectangleRec((Rectangle){ r.x, r.y, r.width, 1 }, T.border);
    Runner *run = &A.run;
    char buf[512], clock[32];
    float x = r.x + 12;
    Rectangle left = { r.x, r.y, r.width * 0.7f, r.height };

    if (run->running) {
        ui_spinner((Vector2){ x + 6, r.y + r.height / 2 }, 6, T.accent);
        fmt_clock(GetTime() - run->t_start, clock, sizeof(clock));
        const char *step = "";
        for (int i = 0; i < run->nvideos; i++) {
            if (run->videos[i].status == RV_RUNNING) { step = run->videos[i].label; break; }
        }
        snprintf(buf, sizeof(buf), "Transcribing  %d/%d done  -  %s  -  %s", runner_count(run, RV_DONE), run->nvideos, step, clock);
        ui_text_in(F.small, buf, (Rectangle){ x + 20, r.y, left.width - 40, r.height }, 0, T.text);
    } else if (run->started) {
        fmt_clock(run->t_end - run->t_start, clock, sizeof(clock));
        int failed = runner_count(run, RV_FAILED);
        bool ok = !run->cancelled && run->exit_code == 0 && failed == 0;
        ui_icon(ok ? ICON_CHECK : ICON_X, (Rectangle){ x, r.y + 6, 14, 14 }, ok ? T.success : T.danger);
        snprintf(buf, sizeof(buf), "Last run %s in %s  -  %d/%d PDFs", ok ? "finished" : (run->cancelled ? "cancelled" : "failed"),
                 clock, runner_count(run, RV_DONE), run->nvideos);
        ui_text_in(F.small, buf, (Rectangle){ x + 20, r.y, left.width - 40, r.height }, 0, T.muted);
    } else {
        ui_text_in(F.small, "Ready", (Rectangle){ x, r.y, 200, r.height }, 0, T.muted);
    }
    if (run->started && ui_hover(left)) ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
    if (run->started && ui_clicked(left, "status:job")) A.view = VIEW_NEW;

    snprintf(buf, sizeof(buf), "LLM: %s", A.llm);
    ui_text_in(F.small, buf, (Rectangle){ r.x + r.width - 212, r.y, 200, r.height }, 2, T.faint);
}

static void draw_toast(void) {
    if (GetTime() > A.toast_until || !A.toast[0]) return;
    float alpha = fminf(1.0f, (float)(A.toast_until - GetTime()) * 3);
    Vector2 sz = ui_measure(F.ui, A.toast);
    Rectangle m = A.main_rect;
    float w = fminf(sz.x + 48, m.width - 40);
    Rectangle r = { m.x + (m.width - w) / 2, m.y + m.height - 64, w, 38 };
    ui_rounded((Rectangle){ r.x, r.y + 3, r.width, r.height }, 0.5f, ColorAlpha(BLACK, 0.35f * alpha));
    ui_rounded(r, 0.5f, ColorAlpha(T.surface_hi, alpha));
    ui_circle((Vector2){ r.x + 18, r.y + r.height / 2 }, 4, ColorAlpha(A.toast_error ? T.danger : T.success, alpha));
    ui_text_in(F.ui, A.toast, (Rectangle){ r.x + 30, r.y, r.width - 42, r.height }, 0, ColorAlpha(T.text, alpha));
}

void app_popup(const char *title, const char *text) {
    snprintf(A.popup_title, sizeof(A.popup_title), "%s", title);
    snprintf(A.popup, sizeof(A.popup), "%s", text);
}

static void draw_popup(void) {
    if (!A.popup_title[0]) return;
    Rectangle screen = { 0, 0, (float)GetScreenWidth(), (float)GetScreenHeight() };
    DrawRectangleRec(screen, (Color){ 0, 0, 0, 140 });
    ui_tooltip("");   // none of what is behind it
    ui_set_cursor(MOUSE_CURSOR_DEFAULT);
    ui_clicked(screen, NULL);   // drawn last, it owns the presses: nothing behind it is clicked
    int lines = 1;
    for (const char *p = A.popup; *p; p++) lines += *p == '\n';
    const float w = fminf(480, screen.width - 40), h = 122 + lines * 20;
    Rectangle box = { (screen.width - w) / 2, (screen.height - h) / 2, w, h };
    ui_rounded((Rectangle){ box.x - 1, box.y - 1, box.width + 2, box.height + 2 }, 0.08f, T.border);
    ui_rounded(box, 0.08f, T.panel);
    ui_text(F.title, A.popup_title, box.x + 22, box.y + 18, T.text);
    float y = box.y + 54;
    for (const char *p = A.popup; p;) {
        const char *nl = strchr(p, '\n');
        char line[512];
        snprintf(line, sizeof(line), "%.*s", nl ? (int)(nl - p) : (int)strlen(p), p);
        ui_text_in(F.ui, line, (Rectangle){ box.x + 22, y, w - 44, 20 }, 0, T.muted);
        y += 20;
        p = nl ? nl + 1 : NULL;
    }
    bool ok = ui_button((Rectangle){ box.x + w - 22 - 90, box.y + h - 50, 90, 32 }, "OK", BTN_PRIMARY, ICON_NONE);
    if (ok || inp_key_pressed(KEY_ENTER) || inp_key_pressed(KEY_ESCAPE)) A.popup_title[0] = '\0';
}

// Recordings whose audio holds no speech: said in a message that stays, as the job may take long
static void report_no_speech(void) {
    static char told[1024];
    static int count;
    int n = 0;
    for (int i = 0; i < A.run.nvideos; i++) n += A.run.videos[i].no_speech;
    if (n == count) return;
    bool more = n > count;
    count = n;
    if (!more) return;   // a new job began
    told[0] = '\0';
    int shown = 0;
    for (int i = 0; i < A.run.nvideos; i++) {
        if (!A.run.videos[i].no_speech) continue;
        size_t len = strlen(told);
        if (shown++ < 5) snprintf(told + len, sizeof(told) - len, "%.120s\n", A.run.videos[i].base);
    }
    size_t len = strlen(told);
    if (n > 5) snprintf(told + len, sizeof(told) - len, "and %d more\n", n - 5);
    len = strlen(told);
    snprintf(told + len, sizeof(told) - len, "\nWhisper found nothing to write down, in three attempts.\nCheck that %s sound, and that %s.",
             n == 1 ? "the recording has" : "the recordings have", n == 1 ? "it is the right one" : "they are the right ones");
    app_popup(n == 1 ? "No speech in this recording" : "No speech in these recordings", told);
}

static void update_window_title(void) {
    Tab *t = app_active_tab();
    char title[600];
    if (A.view == VIEW_LIBRARY && t) snprintf(title, sizeof(title), "%s - eLecTra", app_tab_title(t));
    else snprintf(title, sizeof(title), "eLecTra");
    if (strcmp(title, A.window_title) != 0) {
        snprintf(A.window_title, sizeof(A.window_title), "%s", title);
        SetWindowTitle(title);
    }
}

/* ================================================================ main */

static void usage(void) {
    printf("Usage: electra-gui [options] [file.pdf | video | folder]\n\n"
           "Options:\n"
           "  --listen [socket]   accept commands on a Unix socket (default %s)\n"
           "  --script <file>     run commands from a file ('-' for stdin), replies on stdout;\n"
           "                      the app quits after the last command (exit 1 if an expect failed)\n"
           "  --send [cmd ...]    send one command (or stdin lines) to a running instance and print the reply\n"
           "  --view library|new|courses  start in the given view\n"
           "  --screenshot <png>  save a screenshot after --frames frames (default 45) and quit\n"
           "  --export-icon <png> write the app icon (1024 px) and quit\n"
           "  -h, --help          show this help; run with --script and the 'help' command for the command list\n",
           "/tmp/electra-gui-<uid>.sock");
}

static double last_motion = -10;   // last scroll or pinch: frames run at the display's rate for a while

// Course recordings: requests, streams that finished opening, broken links, playing positions
// A recording from a course (its video, or the sound of its stream) joins the New transcription
// form, with the course's name and its slides folder (the teachers' PDFs, which the slide matcher
// searches): the course folder, or the temporary one when documents are fetched on demand
static void add_course_recording(const char *file, const char *course) {
    app_form_course(course);
    char slides[PATH_LEN];
    courses_slides_dir(course, slides, sizeof(slides));
    if (courses_has_pdfs(slides)) snprintf(A.slides, sizeof(A.slides), "%s", slides);
    app_add_video(file);
    A.handed++;
    app_save_settings();
    toast(false, "Ready to transcribe: %s", base_name(file));
}

// A stream that broke gets a new link by itself. When that takes a sign-in, its window opens if the
// video is in sight or playing; one the user closed stays closed until they ask for it.
static void reconnect_stream(Tab *t, bool in_sight) {
    if (!video_failed(t->video)) {
        t->retries = 0;
        t->retry_at = 0;
        t->retry_asked = t->sign_in_declined = false;
        return;
    }
    const char *path = video_path(t->video);
    if (courses_reconnecting(path)) return;
    bool playing = video_playing(t->video);
    if (t->retries && CO.need_sign_in) {   // the last try ended at a sign-in page
        if (t->retry_asked) t->sign_in_declined = true;
        t->retry_at = 0;   // at once, when they have
        if (t->sign_in_declined || !(playing || in_sight)) return;   // until the user signs in (anywhere), or looks at it
    } else if (GetTime() < t->retry_at) {
        return;
    }
    bool ask = (playing || in_sight) && !t->sign_in_declined;
    if (!courses_reconnect(path, ask)) return;
    t->retry_asked = ask;
    t->retry_at = GetTime() + fmin(30, 5 << (t->retries < 3 ? t->retries : 3));
    t->retries++;
}

static void poll_courses(void) {
    courses_poll();
    StreamReady s;
    while (courses_take_stream(&s)) add_stream(&s);
    char msg[512] = "";
    courses_take_message(msg, sizeof(msg));
    sync_loading_tabs(msg);
    if (msg[0]) toast(true, "%s", msg);
    CourseFileReady f;
    if (courses_take_file(&f)) {   // a course's file, or a link
        if (f.then == THEN_TRANSCRIBE) {
            add_course_recording(f.path, f.course);
        } else if (strncmp(f.path, "http", 4) != 0 && ends_with_ci(f.path, ".pdf")) {
            app_open_for(f.course, f.path, f.page, -1);
        } else if (f.seconds >= 0 && is_video_file(f.path)) {
            app_open_for(f.course, f.path, -1, f.seconds);
        } else {
            plat_open(f.path);
        }
    }
    poll_start();

    static double last_save;
    bool save = GetTime() - last_save > 10;
    for (int i = 0; i < A.ntabs; i++) {
        if (A.tabs[i].kind != TAB_VIDEO) continue;
        Video *v = A.tabs[i].video;
        const char *path = video_path(v);
        if (!courses_is_stream(path)) continue;
        if (save && video_playing(v)) save_stream_position(v);
        reconnect_stream(&A.tabs[i], A.view == VIEW_LIBRARY && (i == A.active || A.tabs[i].beside));
    }
    if (save) last_save = GetTime();
}

// Updates the app and draws one frame, leaving it to the caller to present it. `live`: called from
// inside AppKit's live resize loop, where event polling and scripted commands must not run.
static void app_frame(bool live) {
    float dpi = GetWindowScaleDPI().x;
    if (fabsf(dpi - A.dpi) > 0.01f) {   // moved to a screen with a different scale
        ui_unload_fonts();
        ui_load_fonts(dpi);
        A.dpi = dpi;
    }
    A.frame_ms[A.frame_i++ % 120] = GetFrameTime() * 1000;
    if (!live) {   // scripted commands run between regular frames only
        control_poll();
        cmd_frame_begin();
    }
    inp_begin_frame();

    Vector2 sc = inp_scroll();
    if (sc.x != 0 || sc.y != 0 || inp_magnify() != 0 || inp_scroll_active()) last_motion = GetTime();

    runner_poll(&A.run);
    report_no_speech();
    if (A.was_running && !A.run.running) on_job_finished();
    A.was_running = A.run.running;
    handle_dialog_result();
    handle_drops();
    handle_shortcuts();
    poll_courses();
    tidy_spaces();
    refresh_pdfs();
    bool playing = false;
    for (int i = 0; i < A.ntabs; i++) {
        if (A.tabs[i].kind == TAB_VIDEO) {
            video_update(A.tabs[i].video);
            playing = playing || video_playing(A.tabs[i].video);
        } else if (A.tabs[i].kind == TAB_PDF && i != A.active && !A.tabs[i].beside) {
            pdf_release(A.tabs[i].pdf);   // hidden tabs keep no textures
        }
    }
    for (int k = 0; k < A.nspaces; k++)   // pages that were still being drawn when their group was left
        for (int i = 0; k != A.space && i < A.spaces[k].ntabs; i++)
            if (A.spaces[k].tabs[i].kind == TAB_PDF) pdf_release(A.spaces[k].tabs[i].pdf);
    // no idle sleep while a lecture plays (screen on), nor during a transcription or downloads
    plat_keep_awake(playing ? AWAKE_DISPLAY : A.run.running || courses_downloads_active() || setup_state() == SETUP_RUNNING || update_state() == UPDATE_RUNNING
                  ? AWAKE_SYSTEM : AWAKE_NONE);

    // sidebar slide animation
    float target = A.sidebar_open ? SIDEBAR_W : 0;
    A.sidebar_w += (target - A.sidebar_w) * fminf(1.0f, GetFrameTime() * 16);
    if (fabsf(target - A.sidebar_w) < 0.5f) A.sidebar_w = target;

    static bool told;   // the card is in the sidebar, which may be hidden
    if (!told && update_state() == UPDATE_AVAILABLE) {
        told = true;
        if (!A.sidebar_open) toast(false, "eLecTra %s is available: see the sidebar", update_version());
    }

    float W = (float)GetScreenWidth(), H = (float)GetScreenHeight();
    bool statusbar = A.sidebar_open || A.run.running;   // minimal mode keeps it only while a job runs
    float sh = statusbar ? STATUS_H : 0;
    update_window_title();

    BeginDrawing();
    ClearBackground(T.bg);
    ui_begin_frame();
    hide_cursor = false;

    A.main_rect = (Rectangle){ A.sidebar_w, 0, W - A.sidebar_w, H - sh };
    static int last_view = -1;
    if (A.view != last_view && A.view == VIEW_COURSES) courses_view_entered();
    last_view = A.view;
    if (A.view == VIEW_LIBRARY) draw_library_view(A.main_rect);
    else if (A.view == VIEW_COURSES) draw_courses_view(A.main_rect);
    else if (A.view == VIEW_SETTINGS) draw_settings_view(A.main_rect);
    else draw_new_view(A.main_rect);
    if (A.sidebar_w > 0.5f) draw_sidebar((Rectangle){ A.sidebar_w - SIDEBAR_W, 0, SIDEBAR_W, H - sh });
    if (statusbar) draw_statusbar((Rectangle){ 0, H - sh, W, sh });
    draw_toast();
    draw_popup();

    ui_end_frame();
    if (hide_cursor != IsCursorHidden()) hide_cursor ? HideCursor() : ShowCursor();
}

static void live_resize_frame(void) {
    app_frame(true);
    rlDrawRenderBatchActive();
    SwapScreenBuffer();   // present without polling events: AppKit is in the middle of handling them
}

// Where the window was, if that is still on a screen (its title bar in reach); no larger than the screen
static void place_window(int x, int y, int w, int h) {
    for (int m = 0; m < GetMonitorCount(); m++) {
        Vector2 at = GetMonitorPosition(m);
        int mw = GetMonitorWidth(m), mh = GetMonitorHeight(m);
        if (x + w / 2 < at.x || x + w / 2 >= at.x + mw || y < at.y || y > at.y + mh - 60) continue;
        if (w > mw || h > mh) SetWindowSize(w < mw ? w : mw, h < mh ? h : mh);
        SetWindowPosition(x, y);
        return;
    }
}

int main(int argc, char **argv) {
    const char *screenshot = NULL;
    int screenshot_frames = 45;
    const char *open_path = NULL;
    int start_view = -1;
    char sock[256];
    bool listen = false;
    control_default_socket(sock, sizeof(sock));

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--send")) {
            return control_send(sock, argc - i - 1, argv + i + 1);
        } else if (!strcmp(argv[i], "--listen")) {
            listen = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') snprintf(sock, sizeof(sock), "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--script") && i + 1 < argc) {
            inp_set_exclusive(true);   // a moving real mouse must not disturb the run
            scripted = true;
            char err[512];
            if (!control_add_script(argv[++i], err, sizeof(err))) {
                fprintf(stderr, "electra-gui: %s\n", err);
                return 2;
            }
        } else if (!strcmp(argv[i], "--screenshot") && i + 1 < argc) screenshot = argv[++i];
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) screenshot_frames = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--export-icon") && i + 1 < argc) {   // for packaging (.icns, .desktop)
            Image icon = ui_app_icon(1024);
            bool ok = ExportImage(icon, argv[++i]);
            UnloadImage(icon);
            return ok ? 0 : 1;
        }
        else if (!strcmp(argv[i], "--view") && i + 1 < argc) {
            i++;
            start_view = !strcmp(argv[i], "new") ? VIEW_NEW : !strcmp(argv[i], "courses") ? VIEW_COURSES
                       : !strcmp(argv[i], "settings") ? VIEW_SETTINGS : VIEW_LIBRARY;
        }
        else if (!strncmp(argv[i], "-psn_", 5)) {}   // the process serial number older macOS gives apps started from Finder
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            usage();
            return 0;
        } else open_path = argv[i];
    }
    if (listen) {
        char err[512];
        if (!control_listen(sock, err, sizeof(err))) {
            fprintf(stderr, "electra-gui: %s\n", err);
            return 2;
        }
        fprintf(stderr, "electra-gui: listening on %s\n", sock);
    }

    SetTraceLogLevel(getenv("ELECTRA_GUI_DEBUG") ? LOG_INFO : LOG_WARNING);
    // a script runs out of sight and without sound, unless ELECTRA_SHOW is set: the user may be working meanwhile
    bool quiet = scripted && !getenv("ELECTRA_SHOW");
    SetConfigFlags(FLAG_WINDOW_RESIZABLE | FLAG_WINDOW_HIGHDPI | (quiet ? FLAG_WINDOW_HIDDEN : FLAG_VSYNC_HINT));
    plat_accept_opened_files();   // before the window: files given at launch come during its creation
    int wx, wy, ww = 1320, wh = 840;
    bool placed = session_window(&wx, &wy, &ww, &wh);
    InitWindow(ww, wh, "eLecTra");
    if (quiet) plat_background();
    SetWindowMinSize(980, 720);
    if (placed) place_window(wx, wy, ww, wh);
    plat_style_titlebar(GetWindowHandle(), T.bg.r, T.bg.g, T.bg.b);
    Image icon = ui_app_icon(512);
    plat_set_app_icon(icon);
    UnloadImage(icon);
    SetExitKey(KEY_NULL);
    SetTargetFPS(0);   // paced by vsync and plat_wait_events
    video_audio_init(quiet);

    A.dpi = GetWindowScaleDPI().x;
    ui_load_fonts(A.dpi);
    if (!pdf_init()) {
        TraceLog(LOG_ERROR, "MuPDF initialization failed");
        return 1;
    }
    char conf[PATH_LEN];
    app_config_file(conf, sizeof(conf), "gui.conf");
    if (setup_bundled()[0] && !FileExists(conf)) A.view = VIEW_NEW;   // first use: where the download is offered
    app_make_space(0, "Library");
    load_settings();
    app_scan_library();
    courses_init();
    session_restore();
    if (open_path) {
        if (DirectoryExists(open_path)) app_set_library(open_path);
        else {
            char abs[PATH_LEN];
            make_abs(open_path, abs, sizeof(abs));
            app_open(abs, -1, -1, false);
        }
    }
    if (start_view >= 0) A.view = start_view;

    plat_on_live_resize(GetWindowHandle(), live_resize_frame);
    int frame = 0;
    bool quit = false;
    while (!quit && !WindowShouldClose()) {
        double start = GetTime();
        app_frame(false);
        session_autosave();
        quit = cmd_frame_end() || update_restart;
        if (screenshot && ++frame == screenshot_frames) {
            rlDrawRenderBatchActive();   // the last draws are still batched; flush them into the framebuffer
            Image img = LoadImageFromScreen();
            ExportImage(img, screenshot);
            UnloadImage(img);
            quit = true;
        }
        EndDrawing();
        // While scrolling or zooming, vsync alone paces frames at the display's rate (120 Hz on
        // ProMotion); a software limiter on top makes frames miss vsync slots and judder. Otherwise
        // 60 fps, but waiting on events rather than sleeping, so input is handled as it arrives.
        if (GetTime() - last_motion >= 1.0) {
            double left = start + 1.0 / 60 - GetTime();
            if (left > 0.0005) plat_wait_events(left, (float)GetScreenWidth(), (float)GetScreenHeight());
        }
    }

    if (A.run.running) runner_cancel(&A.run);   // don't leave orphaned pipeline processes behind
    app_save_settings();
    session_save();
    for (int k = 0; k < A.nspaces; k++) {
        app_swap_space(k);
        while (A.ntabs) app_close_tab(A.ntabs - 1);   // also saves the streams' positions
    }
    plat_keep_awake(AWAKE_NONE);
    courses_shutdown();
    runner_free(&A.run);
    control_shutdown();
    pdf_shutdown();
    video_audio_shutdown();
    ui_unload_fonts();
    ui_unload_shapes();
    CloseWindow();
    if (update_restart) update_replace();   // once this process is gone
    return cmd_exit_code();
}
