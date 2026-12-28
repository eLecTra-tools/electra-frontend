// session.c - Saving and reopening what was open (see session.h)
//
// One item a line, fields separated by tabs, the free text (a path, a title) last. shown: 1 the active tab,
// 2 beside it on the right, 3 on the left, 0 neither:
//   window  x y w h
//   view    VIEW_*
//   pdf     shown fit zoom page y x path          y, x: points into the page
//   video   shown time zoomed x y w h path        x y w h: the zoomed region
//   stream  shown time zoomed x y w h path title  a recording on Webex
//   course  shown id name
//   space   id name                               the tabs after it are those of this course
//   in      id                                    the group of tabs shown
//   went    space scroll time path                Back's history, oldest first ("back" without the space, before 1.1)
//   form    path                                  a video of the form
#include "session.h"
#include "app.h"
#include "courses.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SAVE_EVERY 10.0   // seconds
#define MAX_FIELDS 10

static char *saved;       // what the file holds
static bool started;      // restored (or nothing to restore): saving may begin

static void session_path(char *out, int outlen) { app_config_file(out, outlen, "session"); }

/* ---------------------------------------------------------------- saving */

typedef struct { char *s; size_t len, cap; } Text;

static void add(Text *t, const char *fmt, ...) {
    char line[2 * PATH_LEN];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n < 0 || n >= (int)sizeof(line)) return;
    if (t->len + n + 1 > t->cap) {
        size_t cap = (t->cap ? t->cap * 2 : 4096) + n;
        char *grown = realloc(t->s, cap);
        if (!grown) return;
        t->s = grown;
        t->cap = cap;
    }
    memcpy(t->s + t->len, line, n + 1);
    t->len += n;
}

static bool plain(const char *s) { return s[0] && !strpbrk(s, "\t\r\n"); }   // fits in a field

static char *describe(void) {
    Text t = { 0 };
    Vector2 p = GetWindowPosition();
    add(&t, "window\t%d\t%d\t%d\t%d\n", (int)p.x, (int)p.y, GetScreenWidth(), GetScreenHeight());
    add(&t, "view\t%d\n", A.view);
    for (int k = 0; k < A.nspaces; k++) {
        const Space *g = &A.spaces[k];
        const Tab *tabs = k == A.space ? A.tabs : g->tabs;
        int active = k == A.space ? A.active : g->active;
        bool left = k == A.space ? A.beside_left : g->beside_left;
        if (k && app_space_tabs(k)) add(&t, "space\t%d\t%s\n", g->id, plain(g->name) ? g->name : "Course");
        for (int i = 0; i < app_space_tabs(k); i++) {
            const Tab *tab = &tabs[i];
            const char *path = app_tab_path(tab), *title = app_tab_title(tab);
            const Rectangle *z = &tab->zoom;
            int shown = i == active ? 1 : !tab->beside ? 0 : left ? 3 : 2;
            if (tab->kind == TAB_COURSE) {
                if (plain(title)) add(&t, "course\t%d\t%d\t%s\n", shown, tab->course->id, title);
            } else if (!plain(path)) {
                continue;
            } else if (tab->kind == TAB_PDF) {
                PdfPlace at = pdf_place(tab->pdf);
                add(&t, "pdf\t%d\t%d\t%.4f\t%d\t%.1f\t%.1f\t%s\n", shown, at.fit, at.zoom, at.page, at.y, at.x, path);
            } else {
                double time;
                bool zoomed = tab->zoom_on;
                if (tab->kind == TAB_VIDEO) {
                    time = video_time(tab->video);
                    if (video_duration(tab->video) > 0 && time > video_duration(tab->video) - 1) time = 0;   // it ended
                } else {   // not open yet (or it could not be)
                    time = tab->pending->resume_at >= 0 ? tab->pending->resume_at : courses_position(path, NULL);
                    z = &tab->pending->zoom;
                    zoomed = tab->pending->zoom_on;
                }
                bool stream = courses_is_stream(path);
                if (!stream && tab->kind != TAB_VIDEO) continue;
                add(&t, "%s\t%d\t%.0f\t%d\t%.4f\t%.4f\t%.4f\t%.4f\t%s%s%s\n", stream ? "stream" : "video", shown, floor(time), zoomed,
                    z->x, z->y, z->width, z->height, path, stream ? "\t" : "", stream && plain(title) ? title : "");
            }
        }
    }
    add(&t, "in\t%d\n", A.spaces[A.space].id);
    for (int i = 0; i < A.nhist; i++)
        if (plain(A.hist[i].path)) add(&t, "went\t%d\t%.1f\t%.1f\t%s\n", A.hist[i].space, A.hist[i].scroll, A.hist[i].time, A.hist[i].path);
    for (int i = 0; i < A.nvideos; i++)
        if (plain(A.videos[i])) add(&t, "form\t%s\n", A.videos[i]);
    if (A.opt_document && plain(A.doc_name)) add(&t, "document\t%s\n", A.doc_name);
    return t.s;
}

void session_save(void) {
    if (!started) return;
    char *now = describe();
    if (!now || (saved && !strcmp(now, saved))) {
        free(now);
        return;
    }
    char path[PATH_LEN], tmp[PATH_LEN + 8];
    session_path(path, sizeof(path));
    snprintf(tmp, sizeof(tmp), "%s.new", path);
    FILE *f = fopen(tmp, "w");
    bool ok = f && fputs(now, f) >= 0;
    if (f && fclose(f) != 0) ok = false;
    if (ok && rename(tmp, path) == 0) {   // whole, or the one before stays
        free(saved);
        saved = now;
    } else {
        free(now);
    }
}

void session_autosave(void) {
    static double last;
    if (GetTime() - last < SAVE_EVERY) return;
    last = GetTime();
    session_save();
}

/* ---------------------------------------------------------------- restoring */

// The next line's fields; the text after the last expected separator stays whole
static int fields(char *line, char **f) {
    int n = 0;
    line[strcspn(line, "\r\n")] = '\0';
    for (char *p = line; p && n < MAX_FIELDS;) {
        f[n++] = p;
        p = strchr(p, '\t');
        if (p) *p++ = '\0';
    }
    return n;
}

bool session_window(int *x, int *y, int *w, int *h) {
    char path[PATH_LEN], line[256];
    session_path(path, sizeof(path));
    FILE *f = fopen(path, "r");
    if (!f) return false;
    bool ok = fgets(line, sizeof(line), f) && sscanf(line, "window %d %d %d %d", x, y, w, h) == 4 && *w >= 400 && *h >= 300 &&
              *w <= 20000 && *h <= 20000;
    fclose(f);
    return ok;
}

static Rectangle region_of(char **f) {
    Rectangle z = { (float)atof(f[0]), (float)atof(f[1]), (float)atof(f[2]), (float)atof(f[3]) };
    bool ok = z.width > 0 && z.height > 0 && z.x >= 0 && z.y >= 0 && z.x + z.width <= 1.001f && z.y + z.height <= 1.001f;
    return ok ? z : (Rectangle){ 0 };
}

static bool restore_tab(char **f, int n, Tab *t) {
    char err[512];
    *t = (Tab){ 0 };
    if (!strcmp(f[0], "pdf") && n == 8) {
        if (!FileExists(f[7]) || !(t->pdf = pdf_open(f[7], err, sizeof(err)))) return false;
        t->kind = TAB_PDF;
        pdf_set_place(t->pdf, (PdfPlace){ atoi(f[2]) != 0, (float)atof(f[3]), atoi(f[4]), (float)atof(f[5]), (float)atof(f[6]) });
        return true;
    }
    if (!strcmp(f[0], "course") && n == 4) {
        if (!(t->course = calloc(1, sizeof(*t->course)))) return false;
        t->kind = TAB_COURSE;
        t->course->id = atoi(f[2]);
        t->course->quiet = true;
        snprintf(t->course->path, sizeof(t->course->path), "course:%d", t->course->id);
        snprintf(t->course->name, sizeof(t->course->name), "%s", f[3]);
        return true;
    }
    if (!strcmp(f[0], "video") && n == 9) {
        if (!FileExists(f[8]) || !(t->video = video_open(f[8], err, sizeof(err)))) return false;
        t->kind = TAB_VIDEO;
        video_set_speed(t->video, A.video_speed);
        video_set_voice(t->video, A.voice);
        if (atof(f[2]) > 0) video_seek(t->video, atof(f[2]));
        t->zoom = region_of(f + 4);
        t->zoom_on = atoi(f[3]) && t->zoom.width > 0;
        return true;
    }
    if (!strcmp(f[0], "stream") && n == 10 && courses_is_stream(f[8])) {
        Pending *p = calloc(1, sizeof(*p));
        if (!p) return false;
        t->kind = TAB_LOADING;
        t->pending = p;
        p->failed = p->resume = p->paused = true;   // not being opened; asked for when its tab is shown
        p->resume_at = atof(f[2]);
        p->zoom = region_of(f + 4);
        p->zoom_on = atoi(f[3]) && p->zoom.width > 0;
        snprintf(p->key, sizeof(p->key), "%s", f[8]);
        snprintf(p->path, sizeof(p->path), "%s", f[8]);
        snprintf(p->title, sizeof(p->title), "%s", f[9][0] ? f[9] : "Recording");
        return strlen(f[8]) < sizeof(p->key) || (free(p), false);
    }
    return false;
}

static int shown, beside;
static bool left;

static void group_restored(void) {   // its tabs are all there
    A.active = shown >= 0 ? shown : A.ntabs ? A.ntabs - 1 : 0;
    if (shown >= 0 && beside >= 0) app_open_beside(beside, left);
    shown = beside = -1;
}

void session_restore(void) {
    started = true;
    char path[PATH_LEN], last[PATH_LEN + 8], line[2 * PATH_LEN];
    session_path(path, sizeof(path));
    snprintf(last, sizeof(last), "%s.last", path);
    // out of the way while it is read: if a file in it makes the app crash, the next start is without it
    if (rename(path, last) != 0) return;
    FILE *in = fopen(last, "r");
    if (!in) return;
    int view = -1, in_id = 0;
    shown = beside = -1;
    while (fgets(line, sizeof(line), in)) {
        char *f[MAX_FIELDS];
        int n = fields(line, f);
        if (!strcmp(f[0], "view") && n == 2) {
            view = atoi(f[1]);
        } else if (!strcmp(f[0], "back") && n == 4 && A.nhist < MAX_HIST) {
            HistEntry *h = &A.hist[A.nhist++];
            h->scroll = (float)atof(f[1]);
            h->time = atof(f[2]);
            snprintf(h->path, sizeof(h->path), "%s", f[3]);
        } else if (!strcmp(f[0], "went") && n == 5 && A.nhist < MAX_HIST) {
            HistEntry *h = &A.hist[A.nhist++];
            h->space = atoi(f[1]);
            h->scroll = (float)atof(f[2]);
            h->time = atof(f[3]);
            snprintf(h->path, sizeof(h->path), "%s", f[4]);
        } else if (!strcmp(f[0], "space") && n == 3 && atoi(f[1]) > 0) {
            int k = app_make_space(atoi(f[1]), f[2]);
            group_restored();
            app_swap_space(k < 0 ? 0 : k);
        } else if (!strcmp(f[0], "in") && n == 2) {
            in_id = atoi(f[1]);
        } else if (!strcmp(f[0], "form") && n == 2) {
            if (FileExists(f[1])) app_add_video(f[1]);
        } else if (!strcmp(f[0], "document") && n == 2) {
            A.opt_document = true;
            snprintf(A.doc_name, sizeof(A.doc_name), "%s", f[1]);
        } else if (n > 2 && A.ntabs < MAX_TABS) {
            Tab t;
            if (!restore_tab(f, n, &t)) continue;
            if (t.kind == TAB_COURSE && !A.space) {   // from before 1.1, when courses were among the other tabs
                int k = app_make_space(t.course->id, t.course->name);
                if (k > 0) {
                    if (atoi(f[1]) == 1) in_id = t.course->id;
                    A.spaces[k].tabs[0] = t;
                    A.spaces[k].ntabs = 1;
                    continue;
                }
            }
            if (atoi(f[1]) == 1) shown = A.ntabs;
            else if (atoi(f[1])) beside = A.ntabs, left = atoi(f[1]) == 3;
            A.tabs[A.ntabs++] = t;
        }
    }
    fclose(in);
    group_restored();
    app_swap_space(0);
    for (int k = 1; k < A.nspaces; k++) if (A.spaces[k].id == in_id) app_swap_space(k);
    if (view >= VIEW_LIBRARY && view <= VIEW_SETTINGS) A.view = view;
    session_save();
}
