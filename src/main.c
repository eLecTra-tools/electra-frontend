// main.c - eLecTra GUI: transcription library viewer and front-end for the electra pipeline
#include "raylib.h"

#include "pdfview.h"
#include "links.h"
#include "platform.h"
#include "runner.h"
#include "ui.h"

#include <ctype.h>
#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define SIDEBAR_W 248.0f
#define STATUS_H 26.0f
#define TABBAR_H 40.0f
#define TOOLBAR_H 44.0f
#define MAX_TABS 16
#define MAX_LIB 512
#define MAX_HIST 64
#define PATH_LEN 2048

enum { VIEW_LIBRARY, VIEW_NEW };
enum { TAG_LIBRARY, TAG_SLIDES, TAG_OUTPUT, TAG_VIDEOS, TAG_PDF };

typedef struct { char path[PATH_LEN]; char name[512]; } LibEntry;
typedef struct { char path[PATH_LEN]; float scroll; } HistEntry;

static struct {
    int view;
    float dpi;

    char library[PATH_LEN];
    LibEntry lib[MAX_LIB];
    int nlib;
    float lib_scroll;

    PdfDoc *tabs[MAX_TABS];
    int ntabs, active;
    HistEntry hist[MAX_HIST];
    int nhist;

    char course[256], slides[PATH_LEN], output[PATH_LEN], electra[1024];
    char videos[RUN_MAX_VIDEOS][PATH_LEN];
    int nvideos;
    bool opt_force, opt_force_latex, opt_skip_latex, opt_sequential;
    char form_error[256];
    Rectangle slides_rect, output_rect;
    float videos_scroll, cards_scroll, log_scroll;
    bool log_follow;

    Runner run;
    bool was_running;

    char toast[512];
    double toast_until;
    bool toast_error;
    char llm[64];
} A;

/* ================================================================ helpers */

static Rectangle inset(Rectangle r, float d) { return (Rectangle){ r.x + d, r.y + d, r.width - 2 * d, r.height - 2 * d }; }

static bool mod_down(void) {
    return IsKeyDown(KEY_LEFT_SUPER) || IsKeyDown(KEY_RIGHT_SUPER) ||
           IsKeyDown(KEY_LEFT_CONTROL) || IsKeyDown(KEY_RIGHT_CONTROL);
}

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
}

static const char *base_name(const char *p) {
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

static void fmt_clock(double s, char *out, int outlen) {
    int t = (int)s;
    if (t >= 3600) snprintf(out, outlen, "%d:%02d:%02d", t / 3600, (t / 60) % 60, t % 60);
    else snprintf(out, outlen, "%02d:%02d", t / 60, t % 60);
}

static void toast(bool error, const char *fmt, const char *arg) {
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

static void config_file(char *out, int outlen, const char *name) {
    char dir[PATH_LEN];
    plat_config_dir(dir, sizeof(dir));
    snprintf(out, outlen, "%s/%s", dir, name);
}

static void save_settings(void) {
    char dir[PATH_LEN], path[PATH_LEN], parent[PATH_LEN];
    plat_config_dir(dir, sizeof(dir));
    snprintf(parent, sizeof(parent), "%s", dir);
    char *slash = strrchr(parent, '/');
    if (slash) {
        *slash = '\0';
        mkdir(parent, 0755);
    }
    mkdir(dir, 0755);
    config_file(path, sizeof(path), "gui.conf");
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "# eLecTra GUI settings\n");
    fprintf(f, "library=%s\ncourse=%s\nslides=%s\noutput=%s\nelectra=%s\n", A.library, A.course, A.slides, A.output, A.electra);
    fprintf(f, "force=%d\nforce_latex=%d\nskip_latex=%d\nsequential=%d\n",
            A.opt_force, A.opt_force_latex, A.opt_skip_latex, A.opt_sequential);
    fclose(f);
}

static void load_settings(void) {
    snprintf(A.electra, sizeof(A.electra), "electra");
    char path[PATH_LEN], line[PATH_LEN + 64];
    config_file(path, sizeof(path), "gui.conf");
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
        }
        fclose(f);
    }

    // Show which LLM CLI electra is configured with
    snprintf(A.llm, sizeof(A.llm), "not configured");
    config_file(path, sizeof(path), "config");
    f = fopen(path, "r");
    if (f) {
        while (fgets(line, sizeof(line), f)) {
            if (strncmp(line, "LLM_CLI=", 8) == 0) {
                line[strcspn(line, "\r\n")] = '\0';
                snprintf(A.llm, sizeof(A.llm), "%s", line + 8);
            }
        }
        fclose(f);
    }
}

/* ================================================================ library */

static int cmp_lib(const void *a, const void *b) {
    return strcasecmp(((const LibEntry *)a)->name, ((const LibEntry *)b)->name);
}

static void scan_library(void) {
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

static void set_library(const char *path) {
    make_abs(path, A.library, sizeof(A.library));
    A.lib_scroll = 0;
    scan_library();
    save_settings();
}

static bool in_library(const char *path) {
    for (int i = 0; i < A.nlib; i++) if (!strcmp(A.lib[i].path, path)) return true;
    return false;
}

/* ================================================================ documents */

static PdfDoc *active_doc(void) { return A.ntabs ? A.tabs[A.active] : NULL; }

static void push_history(const char *path, float scroll) {
    if (A.nhist == MAX_HIST) {
        memmove(&A.hist[0], &A.hist[1], sizeof(HistEntry) * (MAX_HIST - 1));
        A.nhist--;
    }
    snprintf(A.hist[A.nhist].path, PATH_LEN, "%s", path);
    A.hist[A.nhist].scroll = scroll;
    A.nhist++;
}

static PdfDoc *open_doc(const char *path, int page, bool remember) {
    PdfDoc *cur = active_doc();
    if (remember && cur) push_history(pdf_path(cur), pdf_scroll(cur));
    A.view = VIEW_LIBRARY;

    for (int i = 0; i < A.ntabs; i++) {
        if (!strcmp(pdf_path(A.tabs[i]), path)) {
            A.active = i;
            if (page >= 0) pdf_goto_page(A.tabs[i], page);
            return A.tabs[i];
        }
    }
    if (A.ntabs == MAX_TABS) {
        toast(true, "Too many open tabs; close one first", NULL);
        return NULL;
    }
    char err[512];
    PdfDoc *d = pdf_open(path, err, sizeof(err));
    if (!d) {
        char msg[1024];
        snprintf(msg, sizeof(msg), "Cannot open %s: %s", base_name(path), err);
        toast(true, "%s", msg);
        return NULL;
    }
    int at = A.ntabs ? A.active + 1 : 0;
    memmove(&A.tabs[at + 1], &A.tabs[at], sizeof(PdfDoc *) * (A.ntabs - at));
    A.tabs[at] = d;
    A.ntabs++;
    A.active = at;
    if (page >= 0) pdf_goto_page(d, page);
    return d;
}

static void close_tab(int i) {
    pdf_close(A.tabs[i]);
    memmove(&A.tabs[i], &A.tabs[i + 1], sizeof(PdfDoc *) * (A.ntabs - i - 1));
    A.ntabs--;
    if (A.active >= A.ntabs) A.active = A.ntabs - 1;
    if (A.active < 0) A.active = 0;
}

static void go_back(void) {
    if (A.nhist == 0) return;
    HistEntry h = A.hist[--A.nhist];
    PdfDoc *d = open_doc(h.path, -1, false);
    if (d) pdf_set_scroll(d, h.scroll);
}

/* ================================================================ links */

static void describe_link(const char *uri, const char *doc_path, char *out, int outlen) {
    LinkTarget t;
    char when[32];
    parse_link(uri, doc_path, &t);
    switch (t.kind) {
    case LK_VIDEO:
        fmt_clock(t.seconds, when, sizeof(when));
        snprintf(out, outlen, "Play recording from %s", when);
        break;
    case LK_PDF:
        if (t.page >= 0) snprintf(out, outlen, "Open slide %d of %s", t.page + 1, base_name(t.path));
        else snprintf(out, outlen, "Open %s", base_name(t.path));
        break;
    default:
        snprintf(out, outlen, "%s", uri);
    }
}

static void follow_link(const char *uri, const char *doc_path) {
    LinkTarget t;
    char msg[512];
    parse_link(uri, doc_path, &t);
    switch (t.kind) {
    case LK_VIDEO:
        if (access(t.path, R_OK) != 0) {
            toast(true, "Recording not found: %s", base_name(t.path));
            break;
        }
        plat_play_video(t.path, t.seconds, msg, sizeof(msg));
        toast(false, "%s", msg);
        break;
    case LK_PDF:
        if (access(t.path, R_OK) != 0) toast(true, "Slides not found: %s", base_name(t.path));
        else open_doc(t.path, t.page, true);
        break;
    default:
        plat_open(t.path);
    }
}

/* ================================================================ jobs */

static char job_videos[RUN_MAX_VIDEOS][PATH_LEN];
static char job_out[PATH_LEN], job_slides[PATH_LEN];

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
    args[n++] = "--";
    for (int i = 0; i < A.nvideos; i++) {
        make_abs(A.videos[i], job_videos[i], PATH_LEN);
        args[n++] = job_videos[i];
    }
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

static void command_preview(char *out, size_t outlen) {
    const char *args[RUN_MAX_VIDEOS + 16];
    int n = build_args(args);
    snprintf(out, outlen, "%s", A.electra);
    for (int i = 0; i < n; i++) append_quoted(out, outlen, args[i]);
}

static void start_job(void) {
    A.form_error[0] = '\0';
    trim(A.course);
    if (!A.course[0]) snprintf(A.form_error, sizeof(A.form_error), "Enter the course name.");
    else if (A.nvideos == 0) snprintf(A.form_error, sizeof(A.form_error), "Add at least one lecture video.");
    else if (!A.output[0]) snprintf(A.form_error, sizeof(A.form_error), "Choose an output folder.");
    if (A.form_error[0]) return;

    const char *args[RUN_MAX_VIDEOS + 16];
    int n = build_args(args);
    const char *vids[RUN_MAX_VIDEOS];
    for (int i = 0; i < A.nvideos; i++) vids[i] = job_videos[i];
    char err[512];
    if (!runner_start(&A.run, A.electra, args, n, vids, A.nvideos, job_out, err, sizeof(err))) {
        snprintf(A.form_error, sizeof(A.form_error), "%s", err);
        return;
    }
    A.log_follow = true;
    A.cards_scroll = 0;
    save_settings();
}

static void on_job_finished(void) {
    int failed = runner_count(&A.run, RV_FAILED);
    if (A.run.cancelled) toast(false, "Transcription cancelled", NULL);
    else if (A.run.exit_code == 0 && failed == 0) toast(false, "Transcription finished", NULL);
    else toast(true, "Transcription finished with errors (see log)", NULL);

    char lib[PATH_LEN];
    make_abs(A.library[0] ? A.library : A.run.out_dir, lib, sizeof(lib));
    if (!A.library[0]) set_library(A.run.out_dir);
    else if (!strcmp(lib, A.run.out_dir)) scan_library();
}

static void add_video(const char *path) {
    if (A.nvideos >= RUN_MAX_VIDEOS) return;
    char abs[PATH_LEN];
    make_abs(path, abs, sizeof(abs));
    for (int i = 0; i < A.nvideos; i++) if (!strcmp(A.videos[i], abs)) return;
    snprintf(A.videos[A.nvideos++], PATH_LEN, "%s", abs);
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
        case TAG_LIBRARY: set_library(line); break;
        case TAG_SLIDES: snprintf(A.slides, sizeof(A.slides), "%s", line); break;
        case TAG_OUTPUT: snprintf(A.output, sizeof(A.output), "%s", line); break;
        case TAG_VIDEOS: add_video(line); break;
        case TAG_PDF: open_doc(line, -1, true); break;
        }
    }
}

static void handle_drops(void) {
    if (!IsFileDropped()) return;
    FilePathList files = LoadDroppedFiles();
    Vector2 m = GetMousePosition();
    for (unsigned i = 0; i < files.count; i++) {
        const char *p = files.paths[i];
        if (DirectoryExists(p)) {
            if (A.view == VIEW_NEW && CheckCollisionPointRec(m, A.slides_rect)) snprintf(A.slides, sizeof(A.slides), "%s", p);
            else if (A.view == VIEW_NEW && CheckCollisionPointRec(m, A.output_rect)) snprintf(A.output, sizeof(A.output), "%s", p);
            else if (A.view == VIEW_LIBRARY) set_library(p);
            else toast(false, "Drop folders onto the Slides or Output field", NULL);
        } else if (is_video_file(p)) {
            add_video(p);
            A.view = VIEW_NEW;
        } else if (ends_with_ci(p, ".pdf")) {
            open_doc(p, -1, true);
        }
    }
    UnloadDroppedFiles(files);
}

static void handle_shortcuts(void) {
    if (ui_text_focused() || !mod_down()) {
        if (!ui_text_focused() && A.view == VIEW_LIBRARY && IsKeyPressed(KEY_BACKSPACE)) go_back();
        return;
    }
    if (IsKeyPressed(KEY_ONE)) A.view = VIEW_LIBRARY;
    if (IsKeyPressed(KEY_TWO)) A.view = VIEW_NEW;
    if (IsKeyPressed(KEY_O)) plat_dialog_open(DLG_PDF, "Open a PDF", TAG_PDF);
    if (A.view != VIEW_LIBRARY) return;
    if (IsKeyPressed(KEY_W) && A.ntabs) close_tab(A.active);
    if (IsKeyPressed(KEY_LEFT_BRACKET)) go_back();
    if (IsKeyPressed(KEY_TAB) && A.ntabs) A.active = (A.active + 1) % A.ntabs;
}

/* ================================================================ sidebar */

static void nav_item(Rectangle r, const char *label, int icon, int view) {
    bool active = A.view == view, hover = ui_hover(r);
    if (active || hover) DrawRectangleRounded(r, 0.25f, 8, active ? T.surface : (Color){ 255, 255, 255, 10 });
    if (hover) ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
    ui_icon(icon, (Rectangle){ r.x + 12, r.y + (r.height - 16) / 2, 16, 16 }, active ? T.accent : T.muted);
    ui_text_in(active ? F.bold : F.ui, label, (Rectangle){ r.x + 38, r.y, r.width - 70, r.height }, 0, active ? T.text : T.muted);
    if (ui_clicked(r)) A.view = view;
}

static void draw_sidebar(Rectangle r) {
    DrawRectangleRec(r, T.sidebar);
    DrawRectangleRec((Rectangle){ r.x + r.width - 1, r.y, 1, r.height }, T.border);

    Rectangle logo = { r.x + 18, r.y + 18, 32, 32 };
    DrawRectangleRounded(logo, 0.35f, 8, T.accent);
    ui_icon(ICON_SPARK, inset(logo, 7), WHITE);
    ui_text(F.title, "eLecTra", logo.x + 44, logo.y - 1, T.text);
    ui_text(F.small, "Lecture notes studio", logo.x + 44, logo.y + 21, T.muted);

    float y = r.y + 70;
    nav_item((Rectangle){ r.x + 10, y, r.width - 20, 34 }, "Library", ICON_LIBRARY, VIEW_LIBRARY);
    y += 38;
    Rectangle nr = { r.x + 10, y, r.width - 20, 34 };
    nav_item(nr, "New transcription", ICON_SPARK, VIEW_NEW);
    if (A.run.running) ui_spinner((Vector2){ nr.x + nr.width - 18, nr.y + nr.height / 2 }, 7, T.accent);
    y += 50;

    DrawRectangleRec((Rectangle){ r.x + 18, y, r.width - 36, 1 }, T.border);
    y += 14;
    ui_text(F.small, "LIBRARY", r.x + 20, y + 6, T.faint);
    if (ui_icon_button((Rectangle){ r.x + r.width - 74, y, 28, 28 }, ICON_REFRESH, "Refresh", A.library[0] != 0)) scan_library();
    if (ui_icon_button((Rectangle){ r.x + r.width - 44, y, 28, 28 }, ICON_FOLDER, "Choose library folder", !plat_dialog_busy()))
        plat_dialog_open(DLG_FOLDER, "Choose the folder with your lecture PDFs", TAG_LIBRARY);
    y += 30;

    char shown[512];
    ellipsize_start(F.small, A.library[0] ? A.library : "No folder selected", r.width - 40, shown, sizeof(shown));
    ui_text(F.small, shown, r.x + 20, y, T.muted);
    y += 24;

    Rectangle list = { r.x, y, r.width - 1, r.y + r.height - y - 8 };
    if (A.nlib == 0) {
        const char *hint = A.library[0] ? "No PDFs in this folder" : "Choose a folder with lecture PDFs";
        ui_text_in(F.small, hint, (Rectangle){ r.x + 20, y + 4, r.width - 40, 20 }, 0, T.faint);
        return;
    }

    const float item_h = 32;
    float content = A.nlib * (item_h + 2);
    if (ui_hover(list)) A.lib_scroll -= GetMouseWheelMove() * 32;
    A.lib_scroll = fmaxf(0, fminf(A.lib_scroll, content - list.height));
    if (content <= list.height) A.lib_scroll = 0;

    PdfDoc *cur = active_doc();
    BeginScissorMode((int)list.x, (int)list.y, (int)list.width, (int)list.height);
    for (int i = 0; i < A.nlib; i++) {
        Rectangle it = { r.x + 10, list.y + i * (item_h + 2) - A.lib_scroll, r.width - 20, item_h };
        if (it.y + it.height < list.y || it.y > list.y + list.height) continue;
        bool open = cur && !strcmp(pdf_path(cur), A.lib[i].path) && A.view == VIEW_LIBRARY;
        bool hover = ui_hover(it) && ui_hover(list);
        if (open) DrawRectangleRounded(it, 0.25f, 8, T.accent_soft);
        else if (hover) DrawRectangleRounded(it, 0.25f, 8, T.surface);
        if (hover) {
            ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
            ui_tooltip(A.lib[i].name);
        }
        ui_icon(ICON_DOC, (Rectangle){ it.x + 10, it.y + 8, 16, 16 }, open ? T.accent_hi : T.muted);
        ui_text_in(F.ui, A.lib[i].name, (Rectangle){ it.x + 34, it.y, it.width - 42, it.height }, 0, open ? T.text : T.muted);
        if (hover && ui_clicked(it)) open_doc(A.lib[i].path, -1, false);
    }
    EndScissorMode();
}

/* ================================================================ library view */

static void draw_tabs(Rectangle r) {
    DrawRectangleRec(r, T.bg);
    DrawRectangleRec((Rectangle){ r.x, r.y + r.height - 1, r.width, 1 }, T.border);
    float tw = fminf(230, (r.width - 16) / (float)A.ntabs);
    int close_idx = -1;
    for (int i = 0; i < A.ntabs; i++) {
        Rectangle t = { r.x + 8 + i * tw, r.y + 6, tw - 4, r.height - 6 };
        bool active = i == A.active, hover = ui_hover(t);
        if (active || hover) {
            Color c = active ? T.panel : T.sidebar;
            DrawRectangleRounded(t, 0.3f, 8, c);
            DrawRectangleRec((Rectangle){ t.x, t.y + t.height / 2, t.width, t.height / 2 }, c);
        }
        if (active) DrawRectangleRec((Rectangle){ t.x + 8, t.y, t.width - 16, 2 }, T.accent);
        if (hover) {
            ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
            ui_tooltip(pdf_path(A.tabs[i]));
            if (IsMouseButtonPressed(MOUSE_BUTTON_MIDDLE)) close_idx = i;
        }
        bool notes = in_library(pdf_path(A.tabs[i]));
        ui_icon(notes ? ICON_DOC : ICON_SLIDES, (Rectangle){ t.x + 10, t.y + (t.height - 15) / 2, 15, 15 },
                active ? (notes ? T.accent : T.teal) : T.muted);
        ui_text_in(active ? F.bold : F.ui, pdf_title(A.tabs[i]), (Rectangle){ t.x + 32, t.y, t.width - 32 - 30, t.height }, 0,
                   active ? T.text : T.muted);
        if (ui_clicked(t)) A.active = i;
        if ((hover || active) &&
            ui_icon_button((Rectangle){ t.x + t.width - 26, t.y + (t.height - 22) / 2, 22, 22 }, ICON_X, "Close tab", true))
            close_idx = i;
    }
    if (close_idx >= 0) close_tab(close_idx);
}

static void draw_toolbar(Rectangle r, PdfDoc *d) {
    DrawRectangleRec(r, T.panel);
    DrawRectangleRec((Rectangle){ r.x, r.y + r.height - 1, r.width, 1 }, T.border);
    float cy = r.y + (r.height - 30) / 2;
    char buf[128];

    if (ui_icon_button((Rectangle){ r.x + 10, cy, 30, 30 }, ICON_BACK, "Back (Cmd+[)", A.nhist > 0)) go_back();
    DrawRectangleRec((Rectangle){ r.x + 48, r.y + 12, 1, r.height - 24 }, T.border);
    snprintf(buf, sizeof(buf), "Page %d of %d", pdf_current_page(d) + 1, pdf_page_count(d));
    ui_text_in(F.ui, buf, (Rectangle){ r.x + 60, r.y, 140, r.height }, 0, T.muted);

    float x = r.x + r.width - 10;
    x -= 150;
    if (ui_button((Rectangle){ x, cy, 150, 30 }, "Open externally", BTN_GHOST, ICON_EXTERNAL)) plat_open(pdf_path(d));
    x -= 14;
    DrawRectangleRec((Rectangle){ x, r.y + 12, 1, r.height - 24 }, T.border);
    x -= 38;
    if (ui_icon_button((Rectangle){ x, cy, 30, 30 }, ICON_FIT, "Fit width (0)", true)) pdf_fit_width(d);
    if (pdf_is_fit_width(d)) DrawRectangleRec((Rectangle){ x + 9, cy + 28, 12, 2 }, T.accent);
    x -= 34;
    if (ui_icon_button((Rectangle){ x, cy, 30, 30 }, ICON_ZOOM_IN, "Zoom in (+)", true)) pdf_zoom_by(d, 1.15f);
    x -= 54;
    snprintf(buf, sizeof(buf), "%d%%", (int)roundf(pdf_zoom(d) * 100));
    ui_text_in(F.ui, buf, (Rectangle){ x, r.y, 54, r.height }, 1, T.text);
    x -= 32;
    if (ui_icon_button((Rectangle){ x, cy, 30, 30 }, ICON_ZOOM_OUT, "Zoom out (-)", true)) pdf_zoom_by(d, 1 / 1.15f);
}

static void draw_empty_state(Rectangle r) {
    DrawRectangleRec(r, T.page_bg);
    float cx = r.x + r.width / 2, cy = r.y + r.height / 2 - 40;
    DrawCircleV((Vector2){ cx, cy - 20 }, 34, T.surface);
    ui_icon(ICON_DOC, (Rectangle){ cx - 18, cy - 38, 36, 36 }, T.muted);
    ui_text_in(F.title, "No document open", (Rectangle){ r.x, cy + 26, r.width, 28 }, 1, T.text);
    ui_text_in(F.ui, "Pick a lecture from the library, or drop a PDF anywhere in this window.",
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

static void draw_library_view(Rectangle r) {
    PdfDoc *d = active_doc();
    if (!d) {
        draw_empty_state(r);
        return;
    }
    draw_tabs((Rectangle){ r.x, r.y, r.width, TABBAR_H });
    d = active_doc();   // a tab may have been closed
    if (!d) {
        draw_empty_state((Rectangle){ r.x, r.y + TABBAR_H, r.width, r.height - TABBAR_H });
        return;
    }
    draw_toolbar((Rectangle){ r.x, r.y + TABBAR_H, r.width, TOOLBAR_H }, d);

    Rectangle view = { r.x, r.y + TABBAR_H + TOOLBAR_H, r.width, r.height - TABBAR_H - TOOLBAR_H };
    PdfViewResult res = pdf_view(d, view, A.dpi, !plat_dialog_busy());
    char path[PATH_LEN];
    snprintf(path, sizeof(path), "%s", pdf_path(d));   // following a link may change tabs
    if (res.jumped) push_history(path, res.prev_scroll);
    if (res.hover_uri) {
        char desc[1024];
        describe_link(res.hover_uri, path, desc, sizeof(desc));
        ui_tooltip(desc);
    } else if (res.hover_page >= 0) {
        char desc[64];
        snprintf(desc, sizeof(desc), "Go to page %d", res.hover_page + 1);
        ui_tooltip(desc);
    }
    if (res.clicked_uri) {
        char uri[4096];
        snprintf(uri, sizeof(uri), "%s", res.clicked_uri);
        follow_link(uri, path);
    }
}

/* ================================================================ new transcription view */

static float field_label(const char *label, float x, float y) {
    ui_text(F.small, label, x, y, T.muted);
    return y + 18;
}

static void draw_video_list(Rectangle box) {
    DrawRectangleRounded(box, 0.06f, 8, T.surface);
    DrawRectangleRoundedLinesEx(box, 0.06f, 8, 1, T.border);
    if (A.nvideos == 0) {
        ui_text_in(F.ui, "Drop lecture videos here", (Rectangle){ box.x, box.y + box.height / 2 - 20, box.width, 20 }, 1, T.muted);
        ui_text_in(F.small, "or use Add videos below", (Rectangle){ box.x, box.y + box.height / 2 + 2, box.width, 18 }, 1, T.faint);
        return;
    }
    const float ih = 28;
    float content = A.nvideos * ih + 8;
    if (ui_hover(box)) A.videos_scroll -= GetMouseWheelMove() * 28;
    A.videos_scroll = fmaxf(0, fminf(A.videos_scroll, content - box.height));
    if (content <= box.height) A.videos_scroll = 0;

    int remove = -1;
    BeginScissorMode((int)box.x, (int)box.y + 1, (int)box.width, (int)box.height - 2);
    for (int i = 0; i < A.nvideos; i++) {
        Rectangle it = { box.x + 4, box.y + 4 + i * ih - A.videos_scroll, box.width - 8, ih };
        if (it.y + it.height < box.y || it.y > box.y + box.height) continue;
        bool hover = ui_hover(it) && ui_hover(box);
        if (hover) {
            DrawRectangleRounded(it, 0.3f, 6, T.surface_hi);
            ui_tooltip(A.videos[i]);
        }
        ui_icon(ICON_PLAY, (Rectangle){ it.x + 8, it.y + 8, 12, 12 }, T.teal);
        ui_text_in(F.ui, base_name(A.videos[i]), (Rectangle){ it.x + 28, it.y, it.width - 60, it.height }, 0, T.text);
        if (hover && ui_icon_button((Rectangle){ it.x + it.width - 26, it.y + 3, 22, 22 }, ICON_X, "Remove", !A.run.running))
            remove = i;
    }
    EndScissorMode();
    if (remove >= 0) {
        memmove(&A.videos[remove], &A.videos[remove + 1], (size_t)(A.nvideos - remove - 1) * PATH_LEN);
        A.nvideos--;
    }
}

static void draw_form(Rectangle c) {
    float x = c.x, w = c.width, y = c.y;
    bool busy = A.run.running;

    y = field_label("Course name", x, y);
    ui_textfield((Rectangle){ x, y, w, 32 }, A.course, sizeof(A.course), "e.g. Distributed Systems");
    y += 42;

    char lbl[64];
    snprintf(lbl, sizeof(lbl), "Lecture videos (%d)", A.nvideos);
    y = field_label(lbl, x, y);
    draw_video_list((Rectangle){ x, y, w, 110 });
    y += 116;
    if (ui_button((Rectangle){ x, y, 140, 30 }, "Add videos...", BTN_SECONDARY, ICON_PLUS) && !plat_dialog_busy())
        plat_dialog_open(DLG_VIDEOS, "Select lecture videos", TAG_VIDEOS);
    if (A.nvideos && !busy && ui_button((Rectangle){ x + 148, y, 80, 30 }, "Clear", BTN_GHOST, ICON_NONE)) A.nvideos = 0;
    y += 42;

    y = field_label("Slides folder (optional)", x, y);
    A.slides_rect = (Rectangle){ x, y, w - 40, 32 };
    ui_textfield(A.slides_rect, A.slides, sizeof(A.slides), "Folder with the course slide PDFs");
    if (ui_button((Rectangle){ x + w - 32, y, 32, 32 }, "", BTN_SECONDARY, ICON_FOLDER) && !plat_dialog_busy())
        plat_dialog_open(DLG_FOLDER, "Choose the folder with the course slides", TAG_SLIDES);
    y += 42;

    y = field_label("Output folder", x, y);
    A.output_rect = (Rectangle){ x, y, w - 40, 32 };
    ui_textfield(A.output_rect, A.output, sizeof(A.output), "Where the PDFs are written");
    if (ui_button((Rectangle){ x + w - 32, y, 32, 32 }, " ", BTN_SECONDARY, ICON_FOLDER) && !plat_dialog_busy())
        plat_dialog_open(DLG_FOLDER, "Choose the output folder", TAG_OUTPUT);
    y += 42;

    y = field_label("Options", x, y);
    float half = w / 2;
    ui_checkbox((Rectangle){ x, y, half - 8, 26 }, "Force rebuild", &A.opt_force);
    ui_checkbox((Rectangle){ x + half, y, half, 26 }, "Rebuild LaTeX only", &A.opt_force_latex);
    y += 28;
    ui_checkbox((Rectangle){ x, y, half - 8, 26 }, "Skip LaTeX", &A.opt_skip_latex);
    ui_checkbox((Rectangle){ x + half, y, half, 26 }, "Sequential", &A.opt_sequential);
    y += 36;

    y = field_label("electra command", x, y);
    ui_textfield((Rectangle){ x, y, w, 32 }, A.electra, sizeof(A.electra), "electra");
    y += 42;

    // Command preview, wrapped by width
    char cmd[8192];
    command_preview(cmd, sizeof(cmd));
    Rectangle pv = { x, y, w, 50 };
    DrawRectangleRounded(pv, 0.15f, 8, T.page_bg);
    {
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
    if (ui_hover(pv)) {
        ui_tooltip("Click to copy the command");
        ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
    }
    if (ui_clicked(pv)) {
        SetClipboardText(cmd);
        toast(false, "Command copied to the clipboard", NULL);
    }
    y += 62;

    if (!busy) {
        if (ui_button((Rectangle){ x, y, w, 38 }, "Start transcription", BTN_PRIMARY, ICON_PLAY)) start_job();
    } else if (ui_button((Rectangle){ x, y, w, 38 }, A.run.cancelled ? "Cancelling..." : "Cancel", BTN_DANGER, ICON_STOP)) {
        runner_cancel(&A.run);
    }
    y += 46;
    if (A.form_error[0]) ui_text(F.small, A.form_error, x, y, T.danger);
}

static const char *STAGE_NAMES[RUN_STAGES] = { "Audio", "Whisper", "Prompt", "LaTeX", "PDF" };

static void draw_card(Rectangle r, RunVideo *v) {
    ui_panel(r, T.panel, true);
    Vector2 ic = { r.x + 22, r.y + r.height / 2 };
    if (v->status == RV_RUNNING) ui_spinner(ic, 8, T.accent);
    else if (v->status == RV_DONE) ui_icon(ICON_CHECK, (Rectangle){ ic.x - 9, ic.y - 9, 18, 18 }, T.success);
    else if (v->status == RV_FAILED) ui_icon(ICON_X, (Rectangle){ ic.x - 9, ic.y - 9, 18, 18 }, T.danger);
    else DrawRing(ic, 6, 7.5f, 0, 360, 24, T.faint);

    float right = r.x + r.width - 12;
    char pdf[PATH_LEN];
    snprintf(pdf, sizeof(pdf), "%s/%s.pdf", A.run.out_dir, v->base);
    if (v->status == RV_DONE && FileExists(pdf)) {
        right -= 70;
        if (ui_button((Rectangle){ right, r.y + (r.height - 28) / 2, 70, 28 }, "Open", BTN_SECONDARY, ICON_NONE))
            open_doc(pdf, -1, true);
        right -= 12;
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
        DrawRectangleRounded(sr, 1.0f, 4, c);
        if (ui_hover((Rectangle){ sr.x, r.y, sr.width, r.height })) ui_tooltip(STAGE_NAMES[s]);
    }

    float tx = r.x + 42, tw = bx - 16 - tx;
    ui_text_in(F.bold, v->base, (Rectangle){ tx, r.y + 9, tw, 18 }, 0, T.text);
    ui_text_in(F.small, v->label, (Rectangle){ tx, r.y + 29, tw, 16 }, 0, v->status == RV_FAILED ? T.danger : T.muted);
}

static void draw_log(Rectangle r) {
    DrawRectangleRounded(r, 0.02f, 8, T.page_bg);
    DrawRectangleRoundedLinesEx(r, 0.02f, 8, 1, T.border);
    int n = runner_line_count(&A.run);
    float lh = F.mono.size + 4;
    Rectangle in = inset(r, 10);
    float content = n * lh;
    float max_scroll = fmaxf(0, content - in.height);
    if (ui_hover(r)) {
        float wheel = GetMouseWheelMove();
        if (wheel != 0) {
            A.log_scroll -= wheel * lh * 3;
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
    BeginScissorMode((int)in.x, (int)in.y, (int)in.width, (int)in.height);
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
    EndScissorMode();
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
        DrawRectangleRounded(chip, 1.0f, 8, ColorAlpha(sc, 0.16f));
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
            DrawRectangleRounded(chip, 1.0f, 8, T.surface);
            ui_text_in(F.small, STAGE_NAMES[s], chip, 1, T.text);
            x += tw;
        }
        y += 166;
    } else {
        const float ch = 56, gap = 8;
        float content = run->nvideos * (ch + gap);
        float avail = fminf(content, (c.y + c.height - y) * 0.45f);
        Rectangle area = { c.x, y, c.width, avail };
        if (ui_hover(area)) A.cards_scroll -= GetMouseWheelMove() * 40;
        A.cards_scroll = fmaxf(0, fminf(A.cards_scroll, content - avail));
        BeginScissorMode((int)area.x - 2, (int)area.y, (int)area.width + 4, (int)area.height);
        for (int i = 0; i < run->nvideos; i++) {
            Rectangle card = { c.x, y + i * (ch + gap) - A.cards_scroll, c.width, ch };
            if (card.y + card.height < area.y || card.y > area.y + area.height) continue;
            draw_card(card, &run->videos[i]);
        }
        EndScissorMode();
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

static void draw_new_view(Rectangle r) {
    DrawRectangleRec(r, T.bg);
    float pad = 28;
    ui_text(F.title, "New transcription", r.x + pad, r.y + 22, T.text);
    ui_text(F.ui, "Runs electra in the background: audio, Whisper transcript, slide matching, LaTeX and PDF.",
            r.x + pad, r.y + 50, T.muted);
    float top = r.y + 88;
    float form_w = fminf(420, (r.width - 3 * pad) * 0.45f);
    draw_form((Rectangle){ r.x + pad, top, form_w, r.height - (top - r.y) - pad });
    float px = r.x + pad + form_w + pad;
    draw_progress((Rectangle){ px, top - 4, r.x + r.width - pad - px, r.height - (top - r.y) - pad + 4 });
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
    if (run->started && ui_hover(left)) {
        ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
        if (ui_clicked(left)) A.view = VIEW_NEW;
    }

    snprintf(buf, sizeof(buf), "LLM: %s", A.llm);
    ui_text_in(F.small, buf, (Rectangle){ r.x + r.width - 212, r.y, 200, r.height }, 2, T.faint);
}

static void draw_toast(void) {
    if (GetTime() > A.toast_until || !A.toast[0]) return;
    float alpha = fminf(1.0f, (float)(A.toast_until - GetTime()) * 3);
    Vector2 sz = ui_measure(F.ui, A.toast);
    float w = fminf(sz.x + 48, GetScreenWidth() - 40.0f);
    Rectangle r = { (GetScreenWidth() - w) / 2 + SIDEBAR_W / 2, GetScreenHeight() - STATUS_H - 64, w, 38 };
    if (r.x < 20) r.x = 20;
    DrawRectangleRounded((Rectangle){ r.x, r.y + 3, r.width, r.height }, 0.5f, 8, ColorAlpha(BLACK, 0.35f * alpha));
    DrawRectangleRounded(r, 0.5f, 8, ColorAlpha(T.surface_hi, alpha));
    DrawCircleV((Vector2){ r.x + 18, r.y + r.height / 2 }, 4, ColorAlpha(A.toast_error ? T.danger : T.success, alpha));
    ui_text_in(F.ui, A.toast, (Rectangle){ r.x + 30, r.y, r.width - 42, r.height }, 0, ColorAlpha(T.text, alpha));
}

/* ================================================================ main */

int main(int argc, char **argv) {
    const char *screenshot = NULL;
    int screenshot_frames = 45;
    const char *open_path = NULL;
    int start_view = -1;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--screenshot") && i + 1 < argc) screenshot = argv[++i];
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) screenshot_frames = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--view") && i + 1 < argc) start_view = !strcmp(argv[++i], "new") ? VIEW_NEW : VIEW_LIBRARY;
        else open_path = argv[i];
    }

    SetTraceLogLevel(getenv("ELECTRA_GUI_DEBUG") ? LOG_INFO : LOG_WARNING);
    SetConfigFlags(FLAG_WINDOW_RESIZABLE | FLAG_WINDOW_HIGHDPI | FLAG_MSAA_4X_HINT | FLAG_VSYNC_HINT);
    InitWindow(1320, 840, "eLecTra");
    SetWindowMinSize(980, 720);
    SetExitKey(KEY_NULL);
    SetTargetFPS(60);

    A.dpi = GetWindowScaleDPI().x;
    ui_load_fonts(A.dpi);
    if (!pdf_init()) {
        TraceLog(LOG_ERROR, "MuPDF initialization failed");
        return 1;
    }
    load_settings();
    scan_library();
    if (open_path) {
        if (DirectoryExists(open_path)) set_library(open_path);
        else {
            char abs[PATH_LEN];
            make_abs(open_path, abs, sizeof(abs));
            open_doc(abs, -1, false);
        }
    }
    if (start_view >= 0) A.view = start_view;

    int frame = 0;
    while (!WindowShouldClose()) {
        float dpi = GetWindowScaleDPI().x;
        if (fabsf(dpi - A.dpi) > 0.01f) {   // moved to a screen with a different scale
            ui_unload_fonts();
            ui_load_fonts(dpi);
            A.dpi = dpi;
        }
        runner_poll(&A.run);
        if (A.was_running && !A.run.running) on_job_finished();
        A.was_running = A.run.running;
        handle_dialog_result();
        handle_drops();
        handle_shortcuts();

        float W = (float)GetScreenWidth(), H = (float)GetScreenHeight();
        BeginDrawing();
        ClearBackground(T.bg);
        ui_begin_frame();

        Rectangle main_r = { SIDEBAR_W, 0, W - SIDEBAR_W, H - STATUS_H };
        if (A.view == VIEW_LIBRARY) draw_library_view(main_r);
        else draw_new_view(main_r);
        draw_sidebar((Rectangle){ 0, 0, SIDEBAR_W, H - STATUS_H });
        draw_statusbar((Rectangle){ 0, H - STATUS_H, W, STATUS_H });
        draw_toast();

        ui_end_frame();
        if (screenshot && ++frame == screenshot_frames) {
            Image img = LoadImageFromScreen();
            ExportImage(img, screenshot);
            UnloadImage(img);
            EndDrawing();
            break;
        }
        EndDrawing();
    }

    if (A.run.running) runner_cancel(&A.run);   // don't leave orphaned pipeline processes behind
    save_settings();
    for (int i = 0; i < A.ntabs; i++) pdf_close(A.tabs[i]);
    runner_free(&A.run);
    pdf_shutdown();
    ui_unload_fonts();
    CloseWindow();
    return 0;
}
