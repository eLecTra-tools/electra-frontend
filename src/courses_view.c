// courses_view.c - The Courses view: sign-in, the WeBeep course list and a course's recordings
#include "app.h"
#include "config.h"
#include "courses.h"
#include "input.h"
#include "platform.h"
#include "ui.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <limits.h>
#include <sys/stat.h>
#include <time.h>

static float list_scroll, course_scroll, files_scroll;
static int course_tab;   // 0 recordings, 1 materials, 2 documents
static int scrolled_course = -1;

static void fmt_clock(double s, char *out, int outlen) {
    int t = (int)s;
    if (t >= 3600) snprintf(out, outlen, "%d:%02d:%02d", t / 3600, (t / 60) % 60, t % 60);
    else snprintf(out, outlen, "%d:%02d", t / 60, t % 60);
}

// "19/11/2026 14:24" -> "19 Nov 2026"
static void fmt_date(const char *d, char *out, int outlen) {
    static const char *months[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    int day, mon, year;
    if (sscanf(d, "%d/%d/%d", &day, &mon, &year) == 3 && mon >= 1 && mon <= 12) snprintf(out, outlen, "%d %s %d", day, months[mon - 1], year);
    else snprintf(out, outlen, "%s", d);
}

void courses_view_entered(void) {
    // a quiet check that the list is current: the sign-in window opens only if a second try needs it too
    static bool refreshed;
    if (CO.signed_in && !refreshed && !CO.loading) {
        refreshed = true;
        courses_refresh(false);
    }
}

static float header(Rectangle r, const char *title, const char *subtitle) {
    float pad = 28, tx = r.x + pad;
    if (!A.sidebar_open) {
        if (ui_icon_button((Rectangle){ r.x + 14, r.y + 20, 30, 30 }, ICON_SIDEBAR, "Show sidebar (Cmd+\\)", true)) app_set_sidebar(true);
        tx += 30;
    }
    ui_text(F.title, title, tx, r.y + 22, T.text);
    ui_text(F.ui, subtitle, r.x + pad, r.y + 50, T.muted);
    return tx;
}

static void centered_message(Rectangle r, int icon, const char *title, const char *body, const char *note) {
    float cx = r.x + r.width / 2, cy = r.y + r.height / 2 - 70;
    ui_circle((Vector2){ cx, cy - 20 }, 34, T.surface);
    ui_icon(icon, (Rectangle){ cx - 18, cy - 38, 36, 36 }, T.muted);
    ui_text_in(F.title, title, (Rectangle){ r.x, cy + 26, r.width, 28 }, 1, T.text);
    ui_text_in(F.ui, body, (Rectangle){ r.x + 20, cy + 58, r.width - 40, 20 }, 1, T.muted);
    if (note) ui_text_in(F.small, note, (Rectangle){ r.x + 20, cy + 80, r.width - 40, 20 }, 1, T.faint);
}

// The sign-in window is open, or a request runs: a spinner and what is happening
static void waiting_line(Rectangle r, const char *what) {
    float w = ui_measure(F.ui, what).x + 28;
    float x = r.x + (r.width - w) / 2;
    ui_spinner((Vector2){ x + 8, r.y + r.height / 2 }, 7, T.accent);
    ui_text_in(F.ui, what, (Rectangle){ x + 26, r.y, w, r.height }, 0, T.text);
}

static void draw_signed_out(Rectangle body) {
    centered_message(body, ICON_COURSES, "Your Polimi courses",
                     "Sign in with your Politecnico di Milano account to list your WeBeep courses and watch their recordings here.",
                     "You sign in on the university's own page (SPID, CIE or Polimi credentials); eLecTra never sees your password.");
    float cx = body.x + body.width / 2, y = body.y + body.height / 2 + 44;
    if (CO.loading) {
        waiting_line((Rectangle){ body.x, y, body.width, 36 },
                     CO.signing_in ? "Finish signing in in the window that opened" : "Connecting to WeBeep...");
        if (ui_button((Rectangle){ cx - 50, y + 46, 100, 32 }, "Cancel", BTN_GHOST, ICON_NONE)) courses_sign_out();
    } else if (ui_button((Rectangle){ cx - 80, y, 160, 36 }, "Sign in", BTN_PRIMARY, ICON_COURSES)) {
        courses_sign_in();
    }
    if (CO.error[0] && !CO.loading)
        ui_text_in(F.small, CO.error, (Rectangle){ body.x + 20, y + 48, body.width - 40, 20 }, 1, T.danger);
}

// A strip above a list: the session ended, or the sign-in window is waiting
static float notice(Rectangle r, float y) {
    const char *msg = NULL;
    bool button = false;
    if (CO.signing_in) msg = "Finish signing in in the window that opened";
    else if (CO.need_sign_in) {
        msg = "Your Polimi session has ended. Sign in again to update the lists and play recordings.";
        button = true;
    }
    if (!msg) return y;
    Rectangle n = { r.x + 28, y, r.width - 56, 40 };
    ui_rounded(n, 0.3f, T.accent_soft);
    if (CO.signing_in) ui_spinner((Vector2){ n.x + 18, n.y + 20 }, 6, T.accent);
    else ui_icon(ICON_COURSES, (Rectangle){ n.x + 10, n.y + 12, 16, 16 }, T.accent_hi);
    ui_text_in(F.ui, msg, (Rectangle){ n.x + 34, n.y, n.width - 150, n.height }, 0, T.text);
    if (button && ui_button((Rectangle){ n.x + n.width - 104, n.y + 5, 96, 30 }, "Sign in", BTN_PRIMARY, ICON_NONE)) {
        if (CO.open >= 0) courses_reload();
        else courses_sign_in();
    }
    return y + 52;
}

static int cmp_year(const void *a, const void *b) {
    const char *x = *(const char *const *)a, *y = *(const char *const *)b;
    if (!x[0] != !y[0]) return x[0] ? -1 : 1;   // courses without a year last
    return strcmp(y, x);
}

static float scroll_area(Rectangle list, float *scroll, float content) {
    if (ui_hover(list)) *scroll -= inp_scroll().y;
    *scroll = fmaxf(0, fminf(*scroll, content - list.height));
    if (content <= list.height) *scroll = 0;
    return *scroll;
}

static void draw_course_list(Rectangle r, float top) {
    float pad = 28;
    Rectangle list = { r.x, top, r.width, r.y + r.height - top };
    const char *years[MAX_COURSES];
    int ny = 0;
    for (int i = 0; i < CO.ncourses; i++) {
        bool seen = false;
        for (int j = 0; j < ny; j++) if (!strcmp(years[j], CO.courses[i].year)) seen = true;
        if (!seen) years[ny++] = CO.courses[i].year;
    }
    qsort(years, ny, sizeof(years[0]), cmp_year);

    const float row_h = 54, head_h = 40;
    float content = ny * head_h + CO.ncourses * (row_h + 4) + 20;
    float y = list.y - scroll_area(list, &list_scroll, content);
    if (CO.ncourses == 0) {
        ui_text_in(F.ui, CO.loading ? "Reading your courses..." : "No courses on WeBeep", (Rectangle){ list.x, list.y + 20, list.width, 24 }, 1, T.muted);
        return;
    }
    ui_clip(list);
    for (int k = 0; k < ny; k++) {
        if (y + head_h > list.y && y < list.y + list.height)
            ui_text(F.small, years[k][0] ? years[k] : "OTHER", list.x + pad, y + 16, k == 0 ? T.accent_hi : T.faint);
        y += head_h;
        for (int i = 0; i < CO.ncourses; i++) {
            Course *c = &CO.courses[i];
            if (strcmp(c->year, years[k]) != 0) continue;
            Rectangle it = { list.x + pad - 8, y, list.width - 2 * pad + 16, row_h };
            y += row_h + 4;
            if (it.y + it.height < list.y || it.y > list.y + list.height) continue;
            bool hover = ui_hover(it) && ui_hover(list);
            ui_rounded(it, 0.18f, hover ? T.surface_hi : T.surface);
            if (hover) ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
            ui_icon(ICON_COURSES, (Rectangle){ it.x + 14, it.y + 17, 20, 20 }, hover ? T.accent : T.muted);
            ui_text_in(F.bold, c->name, (Rectangle){ it.x + 48, it.y + 7, it.width - 90, 22 }, 0, T.text);
            ui_text_in(F.small, c->detail, (Rectangle){ it.x + 48, it.y + 29, it.width - 90, 18 }, 0, T.muted);
            ui_icon(ICON_CHEVRON, (Rectangle){ it.x + it.width - 30, it.y + 19, 16, 16 }, T.faint);
            bool visible = it.y >= list.y - 1 && it.y + it.height <= list.y + list.height + 1;
            if (ui_clicked(it, visible ? c->name : NULL) && ui_hover(list)) app_open_course(i);   // in its own tab
        }
    }
    ui_unclip();
}

/* ---- the notes of a recording */

#define MAX_NOTES 8
typedef char NotePath[2048];

static void add_unique(NotePath *out, int *n, const char *path) {
    char real[PATH_MAX];
    if (*n >= MAX_NOTES || !realpath(path, real)) return;
    for (int k = 0; k < *n; k++) if (!strcmp(out[k], real)) return;
    snprintf(out[(*n)++], sizeof(NotePath), "%s", real);
}

// Every notes PDF made from a recording, the latest first: those eLecTra remembers writing, then
// any with its file name in the course's Notes folder, the form's output folder or the Library
static int notes_of(const Recording *rec, NotePath *out) {
    int n = courses_notes_of(rec, out, MAX_NOTES);
    char base[400], cand[2600];
    courses_recording_base(rec, base, sizeof(base));
    if (A.output[0]) {
        snprintf(cand, sizeof(cand), "%s/%s.pdf", A.output, base);
        add_unique(out, &n, cand);
    }
    snprintf(cand, sizeof(cand), "%s.pdf", base);
    for (int i = 0; i < A.nlib; i++) {
        const char *b = strrchr(A.lib[i].path, '/');
        if (b && !strcmp(b + 1, cand)) add_unique(out, &n, A.lib[i].path);
    }
    return n;
}

// "~/uni/anndl/Notes", for a notes file
static void folder_of(const char *path, char *out, int outlen) {
    const char *home = getenv("HOME"), *slash = strrchr(path, '/');
    int len = slash ? (int)(slash - path) : (int)strlen(path);
    size_t hl = home ? strlen(home) : 0;
    if (hl && (size_t)len >= hl && !strncmp(path, home, hl) && (path[hl] == '/' || (size_t)len == hl))
        snprintf(out, outlen, "~%.*s", len - (int)hl, path + hl);
    else snprintf(out, outlen, "%.*s", len, path);
}

// The list of a recording's notes, open under its button
static char menu_key[160];      // its recording, "" when closed
static Rectangle menu_button;   // the button, as drawn this frame
static bool menu_seen;          // the button was drawn this frame (its row is on screen)

static void draw_notes_menu(Rectangle view) {
    if (!menu_key[0]) return;
    Recording *rec = NULL;
    for (int i = 0; i < CO.nrecs && !rec; i++) if (!strcmp(CO.recs[i].key, menu_key)) rec = &CO.recs[i];
    NotePath paths[MAX_NOTES];
    int n = rec && menu_seen ? notes_of(rec, paths) : 0;
    if (n < 2 || inp_key_pressed(KEY_ESCAPE)) {
        menu_key[0] = '\0';
        return;
    }
    const float item_h = 48, w = fminf(460, view.width - 40);
    Rectangle box = { menu_button.x + menu_button.width - w, menu_button.y + menu_button.height + 6, w, n * item_h + 12 };
    if (box.y + box.height > view.y + view.height) box.y = menu_button.y - 6 - box.height;
    if (box.x < view.x + 8) box.x = view.x + 8;
    if (inp_pressed(MOUSE_BUTTON_LEFT) && !ui_hover(box) && !ui_hover(menu_button)) {
        menu_key[0] = '\0';
        return;
    }
    ui_rounded((Rectangle){ box.x - 1, box.y - 1, box.width + 2, box.height + 2 }, 0.06f, T.border);
    ui_rounded(box, 0.06f, T.panel);
    for (int i = 0; i < n; i++) {
        Rectangle it = { box.x + 6, box.y + 6 + i * item_h, box.width - 12, item_h };
        bool hover = ui_hover(it);
        if (hover) {
            ui_rounded(it, 0.15f, T.surface_hi);
            ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
        }
        ui_icon(ICON_DOC, (Rectangle){ it.x + 10, it.y + 16, 16, 16 }, hover ? T.accent : T.muted);
        char folder[2048], name[64], shown[2100];
        folder_of(paths[i], folder, sizeof(folder));
        struct stat st;
        name[0] = '\0';
        if (stat(paths[i], &st) == 0) strftime(name, sizeof(name), "Written %d %b %Y, %H:%M", localtime(&st.st_mtime));
        ui_ellipsize(F.ui, folder, it.width - 46, shown, sizeof(shown));
        ui_text(F.ui, shown, it.x + 36, it.y + 6, T.text);
        ui_text(F.small, name, it.x + 36, it.y + 27, T.muted);
        char label[2200];
        snprintf(label, sizeof(label), "Notes in %s", folder);
        if (ui_clicked(it, label)) {
            menu_key[0] = '\0';
            app_open(paths[i], -1, -1, true);
            return;
        }
    }
}

// The notes button of a recording row, when it has notes: opens them, or the list of them.
// Returns the width taken from the right.
// A recording downloaded into the course folder plays from there: no Webex, works offline. It
// starts where it was left when streamed. Next to it, a button moves the file to the Trash.
static char del_key[160];       // the recording whose deletion is being confirmed, "" when none
static Rectangle del_button;    // its button, as drawn this frame
static bool del_seen;           // the button was drawn this frame (its row is on screen)

static float local_action(Rectangle it, float right, const Recording *rec, bool visible, bool *on_button) {
    char path[2048];
    courses_recording_path(rec, path, sizeof(path));
    *on_button = false;
    if (!FileExists(path)) return 0;
    int st = courses_recording_state(rec, NULL);
    bool busy = st == REC_PREPARING || st == REC_QUEUED || st == REC_DOWNLOADING;
    Rectangle btn = { right - 30, it.y + (it.height - 30) / 2, 30, 30 };
    Rectangle del = { btn.x - 34, btn.y, 30, 30 };
    *on_button = ui_hover(btn) || ui_hover(del);
    char name[320];
    snprintf(name, sizeof(name), "Play the downloaded video: %s", rec->title);
    if (ui_icon_button(btn, ICON_VIDEO, name, visible)) {
        const char *stream = courses_stream_of(rec);
        double dur = 0, t = stream ? courses_position(stream, &dur) : 0;
        app_open(path, -1, t > 5 && (dur <= 0 || t < dur - 15) ? t : 0, true);
    }
    if (ui_hover(btn)) ui_tooltip("Play the downloaded video (from the course folder, not from Webex)");
    bool asking = !strcmp(del_key, rec->key);
    if (asking) {
        del_button = del;
        del_seen = true;
        ui_rounded(del, 0.3f, (Color){ T.danger.r, T.danger.g, T.danger.b, 50 });
    }
    snprintf(name, sizeof(name), "Delete the downloaded video: %s", rec->title);
    if (ui_icon_button(del, ICON_TRASH, name, visible && !busy)) {
        if (asking) del_key[0] = '\0';
        else {
            snprintf(del_key, sizeof(del_key), "%s", rec->key);
            del_button = del;
            del_seen = true;
            menu_key[0] = '\0';   // one popup at a time
        }
    }
    if (ui_hover(del) && !asking) ui_tooltip("Delete the downloaded video (moves it to the Trash)");
    return 72;
}

static void fmt_size(long long bytes, char *out, int outlen) {
    if (bytes >= 1000LL * 1000 * 1000) snprintf(out, outlen, "%.1f GB", bytes / 1e9);
    else snprintf(out, outlen, "%lld MB", (bytes + 500000) / 1000000);
}

// "Move to the Trash?" under the delete button of a downloaded recording
static void draw_delete_confirm(Rectangle view) {
    if (!del_key[0]) return;
    Recording *rec = NULL;
    for (int i = 0; i < CO.nrecs && !rec; i++) if (!strcmp(CO.recs[i].key, del_key)) rec = &CO.recs[i];
    char path[2048];
    if (rec) courses_recording_path(rec, path, sizeof(path));
    struct stat st;
    if (!rec || !del_seen || stat(path, &st) != 0 || inp_key_pressed(KEY_ESCAPE)) {
        del_key[0] = '\0';
        return;
    }
    const float w = fminf(420, view.width - 40), h = 136;
    Rectangle box = { del_button.x + del_button.width - w, del_button.y + del_button.height + 6, w, h };
    if (box.y + box.height > view.y + view.height) box.y = del_button.y - 6 - box.height;
    if (box.x < view.x + 8) box.x = view.x + 8;
    if (inp_pressed(MOUSE_BUTTON_LEFT) && !ui_hover(box) && !ui_hover(del_button)) {
        del_key[0] = '\0';
        return;
    }
    ui_rounded((Rectangle){ box.x - 1, box.y - 1, box.width + 2, box.height + 2 }, 0.08f, T.border);
    ui_rounded(box, 0.08f, T.panel);
    float x = box.x + 16, tw = box.width - 32;
    ui_text(F.bold, "Move the downloaded video to the Trash?", x, box.y + 14, T.text);
    const char *base = strrchr(path, '/');
    char size[32], line[600], shown[600];
    fmt_size((long long)st.st_size, size, sizeof(size));
    snprintf(line, sizeof(line), "%s  -  %s", base ? base + 1 : path, size);
    ui_ellipsize(F.small, line, tw, shown, sizeof(shown));
    ui_text(F.small, shown, x, box.y + 40, T.muted);
    const char *after = courses_stream_of(rec) ? "Its notes will play the recording on Webex instead."
                                               : "Its notes will not find the video until it is downloaded again.";
    ui_text_in(F.small, after, (Rectangle){ x, box.y + 58, tw, 18 }, 0, T.muted);
    Rectangle cancel = { box.x + box.width - 16 - 90, box.y + h - 46, 90, 32 };
    Rectangle go = { cancel.x - 10 - 150, cancel.y, 150, 32 };
    if (ui_button(cancel, "Cancel", BTN_SECONDARY, ICON_NONE)) {
        del_key[0] = '\0';
        return;
    }
    if (ui_button(go, "Move to Trash", BTN_DANGER, ICON_TRASH)) {
        del_key[0] = '\0';
        app_close_file(path);   // a tab playing it closes first (its file goes away)
        char err[512] = "";
        if (courses_delete_recording(rec, err, sizeof(err))) toast(false, "Moved %s to the Trash", base ? base + 1 : path);
        else {
            char msg[700];
            snprintf(msg, sizeof(msg), "Cannot delete the video: %s", err);
            toast(true, "%s", msg);
        }
    }
}

static float notes_action(Rectangle it, float right, const Recording *rec, bool visible, bool *on_button) {
    NotePath paths[MAX_NOTES];
    int n = notes_of(rec, paths);
    *on_button = false;
    if (!n) return 0;
    Rectangle btn = { right - 30, it.y + (it.height - 30) / 2, 30, 30 };
    *on_button = ui_hover(btn);
    char name[320], tip[2200], folder[2048];
    snprintf(name, sizeof(name), "Open the notes: %s", rec->title);
    folder_of(paths[0], folder, sizeof(folder));
    if (n == 1) snprintf(tip, sizeof(tip), "Open the notes (in %s)", folder);
    else snprintf(tip, sizeof(tip), "%d transcriptions: choose the notes to open", n);
    bool open = !strcmp(menu_key, rec->key);
    if (open) {
        menu_button = btn;
        menu_seen = true;
        ui_rounded(btn, 0.3f, T.accent_soft);
    }
    if (ui_icon_button(btn, ICON_DOC, name, visible)) {
        if (n == 1) app_open(paths[0], -1, -1, true);
        else if (open) menu_key[0] = '\0';
        else {
            del_key[0] = '\0';   // one popup at a time
            snprintf(menu_key, sizeof(menu_key), "%s", rec->key);
            menu_button = btn;
            menu_seen = true;
        }
    }
    if (*on_button && !open) ui_tooltip(tip);
    if (n > 1) {   // how many
        char count[8];
        snprintf(count, sizeof(count), "%d", n);
        Vector2 c = { btn.x + btn.width - 3, btn.y + 5 };
        ui_circle(c, 7, T.accent);
        ui_text_in(F.tiny, count, (Rectangle){ c.x - 7, c.y - 8, 14, 16 }, 1, WHITE);
    }
    return 38;
}

// The transcription end of a recording row: a button, or how far its download is. Returns the
// width taken from the right; *on_button: the pointer is on the button (the row must not take the click)
static float transcribe_action(Rectangle it, float right, const Recording *rec, bool visible, bool *on_button) {
    double progress = -1;
    int st = courses_recording_state(rec, &progress);
    *on_button = false;
    if (st == REC_PREPARING || st == REC_QUEUED || st == REC_DOWNLOADING) {
        Rectangle stop = { right - 30, it.y + (it.height - 30) / 2, 30, 30 };
        *on_button = ui_hover(stop);
        char name[320];
        snprintf(name, sizeof(name), "Stop: %s", rec->title);
        if (ui_icon_button(stop, ICON_X, name, visible)) {
            courses_stop_transcribe(rec);
            if (A.start_waiting && A.expected > 0) A.expected--;   // not one that failed to come
            return 38;
        }
        if (*on_button) ui_tooltip("Stop: it is not downloaded nor transcribed");
        right -= 34;
        Rectangle box = { right - 110, it.y, 110, it.height };
        if (st != REC_DOWNLOADING) {
            ui_text_in(F.small, st == REC_PREPARING ? "Asking Webex..." : "Waiting...", box, 2, T.muted);
            return 154;
        }
        char pct[32] = "Downloading";
        if (progress >= 0) snprintf(pct, sizeof(pct), "Downloading %d%%", (int)(progress * 100));
        ui_text_in(F.small, pct, (Rectangle){ box.x, it.y + 6, box.width, it.height / 2 }, 2, T.accent_hi);
        Rectangle bar = { box.x + 10, it.y + it.height / 2 + 9, box.width - 10, 3 };
        ui_rounded(bar, 1, T.border);
        if (progress >= 0) ui_rounded((Rectangle){ bar.x, bar.y, bar.width * (float)progress, bar.height }, 1, T.accent);
        return 154;
    }
    Rectangle btn = { right - 30, it.y + (it.height - 30) / 2, 30, 30 };
    *on_button = ui_hover(btn);
    char tip[320];
    if (st == REC_NO_DOWNLOAD) {
        snprintf(tip, sizeof(tip), "Cannot transcribe: the teacher turned off downloads of %s", rec->title);
        ui_icon_button(btn, ICON_SPARK, tip, false);
        if (*on_button) ui_tooltip("The teacher turned off downloads of this recording, so it cannot be transcribed");
    } else {
        snprintf(tip, sizeof(tip), "Transcribe: %s", rec->title);
        if (ui_icon_button(btn, ICON_SPARK, tip, visible)) courses_transcribe(rec);
        if (*on_button) ui_tooltip(st == REC_LOCAL ? "Add to the New transcription form (downloaded)"
                                                   : "Transcribe: download it (if the teacher allows it) and add it to the New transcription form");
    }
    return 38;
}

static bool recording_row(Rectangle it, const Recording *rec, bool hover, bool visible) {
    bool opening = !strcmp(CO.opening, rec->key);
    ui_rounded(it, 0.18f, hover ? T.surface_hi : T.surface);

    Vector2 c = { it.x + 26, it.y + it.height / 2 };
    ui_circle(c, 15, opening || hover ? T.accent : T.panel);
    if (opening) ui_spinner(c, 7, WHITE);
    else ui_icon(ICON_PLAY, (Rectangle){ c.x - 7, c.y - 7, 14, 14 }, hover ? WHITE : T.muted);

    float x = it.x + 54, right = it.x + it.width - 14;
    // right side: transcription, duration, then the playing position
    bool on_button, on_notes, on_local;
    right -= transcribe_action(it, right + 6, rec, visible, &on_button);
    right -= notes_action(it, right + 6, rec, visible, &on_notes);
    right -= local_action(it, right + 6, rec, visible, &on_local);
    on_button = on_button || on_notes || on_local;
    char buf[96];
    if (rec->duration[0]) {
        ui_text_in(F.small, rec->duration, (Rectangle){ right - 64, it.y, 64, it.height }, 2, T.muted);
        right -= 76;
    }
    const char *path = courses_stream_of(rec);
    double dur = 0, t = path ? courses_position(path, &dur) : 0;
    if (t > 5 && dur > 0) {
        Rectangle bar = { right - 90, it.y + it.height / 2 + 9, 90, 3 };
        bool done = t >= dur - 15;
        if (done) snprintf(buf, sizeof(buf), "Watched");
        else {
            char at[32];
            fmt_clock(t, at, sizeof(at));
            snprintf(buf, sizeof(buf), "Resume %s", at);
        }
        ui_text_in(F.small, buf, (Rectangle){ bar.x - 20, it.y + 6, bar.width + 20, it.height / 2 }, 2, done ? T.success : T.accent_hi);
        ui_rounded(bar, 1, T.border);
        ui_rounded((Rectangle){ bar.x, bar.y, bar.width * (float)fmin(1, t / dur), bar.height }, 1, done ? T.success : T.accent);
        right -= 104;
    }

    float ty = it.y + 8;
    char date[48] = "";
    fmt_date(rec->date, date, sizeof(date));
    float lx = x;
    if (rec->kind[0]) {   // kind chip
        float kw = ui_measure(F.tiny, rec->kind).x + 12;
        Rectangle chip = { lx, ty + 2, kw, 16 };
        bool lecture = !strcmp(rec->kind, "Lezione");
        ui_rounded(chip, 0.5f, lecture ? T.accent_soft : T.panel);
        ui_text_in(F.tiny, rec->kind, chip, 1, lecture ? T.accent_hi : T.muted);
        lx += kw + 8;
    }
    if (date[0]) ui_text_in(F.small, date, (Rectangle){ lx, ty, 160, 20 }, 0, T.muted);
    if (opening) {
        float dw = date[0] ? ui_measure(F.small, date).x + 12 : 0;
        snprintf(buf, sizeof(buf), "%s...", CO.signing_in ? "Waiting for sign-in" : CO.opening_step);
        ui_text_in(F.small, buf, (Rectangle){ lx + dw, ty, 220, 20 }, 0, T.accent_hi);
    }
    ui_text_in(F.bold, rec->title, (Rectangle){ x, it.y + 28, right - x, 22 }, 0, T.text);
    return on_button;
}

static const char *extension(const CourseFile *m) {
    const char *dot = strrchr(m->file, '.');
    return dot && strlen(dot) <= 6 ? dot + 1 : "";
}

static bool is_pdf(const CourseFile *m) { return !strcasecmp(extension(m), "pdf"); }

// The New transcription form, for this course: its name, and its folder as the slides folder
static void use_course_for_transcription(const char *dir) {
    app_form_course(CO.courses[CO.open].name);
    snprintf(A.slides, sizeof(A.slides), "%s", dir);
    app_save_settings();
    A.view = VIEW_NEW;
}

// visible: entirely inside the list (registered for scripts); in_list: the pointer is over the list
static void file_row(Rectangle it, const CourseFile *m, bool visible, bool in_list) {
    // at the left end of a PDF: whether transcriptions use it as slides
    bool pdf = is_pdf(m), slides = courses_is_slides(m);
    if (pdf) {
        Rectangle b = { it.x, it.y + (it.height - 30) / 2, 30, 30 };
        bool over = ui_hover(b) && in_list;
        char name[320];
        snprintf(name, sizeof(name), "%s: %s", slides ? "Slides" : "Not slides", m->name);
        ui_rounded(b, 0.3f, slides ? T.accent_soft : over ? T.surface_hi : T.bg);
        ui_icon(ICON_SLIDES, (Rectangle){ b.x + 7, b.y + 7, 16, 16 }, slides ? T.accent_hi : T.faint);
        if (over) {
            ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
            ui_tooltip(slides ? "Used as slides by transcriptions. Click to leave it out" : "Not used by transcriptions. Click to use it as slides");
        }
        if (ui_clicked(b, visible ? name : NULL) && in_list) courses_use_as_slides(m, !slides);
    }
    it.x += 38;
    it.width -= 38;
    bool hover = ui_hover(it) && in_list;
    ui_rounded(it, 0.2f, hover ? T.surface_hi : T.surface);
    bool link = !m->file[0];
    double progress = -1;
    int st = courses_material_state(m, &progress);
    ui_icon(link ? ICON_EXTERNAL : ICON_DOC, (Rectangle){ it.x + 14, it.y + (it.height - 18) / 2, 18, 18 }, st == MAT_LOCAL ? T.accent : T.muted);
    float x = it.x + 44, right = it.x + it.width - 12;

    // right side: the state
    Rectangle state = { right - 110, it.y, 110, it.height };
    bool on_stop = false;
    if (st == MAT_QUEUED || st == MAT_DOWNLOADING) {
        Rectangle stop = { right - 26, it.y + (it.height - 28) / 2, 28, 28 };
        on_stop = ui_hover(stop) && in_list;
        char name[320];
        snprintf(name, sizeof(name), "Stop: %s", m->name);
        if (ui_icon_button(stop, ICON_X, name, visible) && in_list) courses_stop_material(m);
        if (on_stop) ui_tooltip("Stop this download");
        state.x -= 32;
    }
    if (link) ui_text_in(F.small, "Opens in the browser", state, 2, T.faint);
    else if (st == MAT_LOCAL) {
        ui_icon(ICON_CHECK, (Rectangle){ state.x + state.width - 14, state.y + (state.height - 14) / 2, 14, 14 }, T.success);
        ui_text_in(F.small, "Downloaded", (Rectangle){ state.x, state.y, state.width - 20, state.height }, 2, T.muted);
    } else if (st == MAT_QUEUED) ui_text_in(F.small, "Waiting...", state, 2, T.muted);
    else if (st == MAT_DOWNLOADING) {
        Rectangle bar = { state.x + 20, state.y + state.height / 2 - 2, state.width - 20, 4 };
        ui_rounded(bar, 1, T.border);
        if (progress >= 0) ui_rounded((Rectangle){ bar.x, bar.y, bar.width * (float)progress, bar.height }, 1, T.accent);
        else ui_spinner((Vector2){ bar.x - 10, bar.y + 2 }, 5, T.accent);
    } else {
        ui_icon(ICON_DOWNLOAD, (Rectangle){ state.x + state.width - 16, state.y + (state.height - 16) / 2, 16, 16 }, hover ? T.text : T.faint);
    }
    right = state.x - 10;

    const char *ext = extension(m);
    float lx = x;
    if (ext[0]) {
        char up[8];
        snprintf(up, sizeof(up), "%s", ext);
        for (char *p = up; *p; p++) if (*p >= 'a' && *p <= 'z') *p -= 32;
        float w = ui_measure(F.tiny, up).x + 10;
        Rectangle chip = { right - w, it.y + (it.height - 16) / 2, w, 16 };
        ui_rounded(chip, 0.5f, T.panel);
        ui_text_in(F.tiny, up, chip, 1, T.muted);
        right -= w + 10;
    }
    ui_text_in(F.ui, m->name, (Rectangle){ lx, it.y, right - lx, it.height }, 0, T.text);

    if (on_stop) {   // the row must not take the press from it
        if (visible) ui_register("item", m->name, NULL, it, true);
        return;
    }
    if (hover) {
        ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
        ui_tooltip(link ? m->url : st == MAT_LOCAL ? "Open" : "Download and open");
    }
    if (ui_clicked(it, visible ? m->name : NULL) && in_list) courses_material_get(m, THEN_OPEN);
}

// At the right end of a group's title: how many of its PDFs are slides, and all of them or none at a click
static void group_slides(Rectangle h, int first, bool in_list) {
    const CourseFile *g = &CO.materials[first];
    int pdfs = 0, used = 0, end = first;
    for (; end < CO.nmaterials && !strcmp(CO.materials[end].section, g->section) && !strcmp(CO.materials[end].folder, g->folder); end++) {
        pdfs += is_pdf(&CO.materials[end]);
        used += courses_is_slides(&CO.materials[end]);
    }
    if (!pdfs) return;
    char what[64], name[320];
    snprintf(what, sizeof(what), "%d of %d used as slides", used, pdfs);
    const char *act = used ? "Use none" : "Use all";
    snprintf(name, sizeof(name), "%s: %s", act, g->folder[0] ? g->folder : g->section);
    Rectangle b = { h.x + h.width - 62, h.y, 62, h.height };
    bool over = ui_hover(b) && in_list;
    ui_text_in(F.small, act, b, 2, over ? T.text : T.accent_hi);
    ui_text_in(F.small, what, (Rectangle){ b.x - 180, h.y, 168, h.height }, 2, T.faint);
    if (over) ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
    if (ui_clicked(b, name) && in_list)
        for (int i = first; i < end; i++) courses_use_as_slides(&CO.materials[i], !used);
}

static void draw_materials(Rectangle r, float top) {
    float pad = 28;
    Rectangle list = { r.x, top, r.width, r.y + r.height - top };
    if (CO.nmaterials == 0) {
        if (CO.materials_loading) waiting_line((Rectangle){ list.x, list.y + 20, list.width, 30 }, "Reading the course page...");
        else ui_text_in(F.ui, "No files or links on this course page", (Rectangle){ list.x, list.y + 20, list.width, 24 }, 1, T.muted);
        return;
    }
    const float row_h = 44, head_h = 42, sub_h = 30;
    float content = 20;
    for (int i = 0; i < CO.nmaterials; i++) {
        const CourseFile *m = &CO.materials[i], *p = i ? &CO.materials[i - 1] : NULL;
        if (!p || strcmp(p->section, m->section)) content += head_h;
        if (m->folder[0] && (!p || strcmp(p->folder, m->folder) || strcmp(p->section, m->section))) content += sub_h;
        content += row_h + 4;
    }
    float y = list.y - scroll_area(list, &files_scroll, content);
    ui_clip(list);
    for (int i = 0; i < CO.nmaterials; i++) {
        const CourseFile *m = &CO.materials[i], *p = i ? &CO.materials[i - 1] : NULL;
        if (!p || strcmp(p->section, m->section)) {
            if (y + head_h > list.y && y < list.y + list.height) {
                ui_text(F.bold, m->section[0] ? m->section : "Course page", list.x + pad, y + 16, T.text);
                if (!m->folder[0]) group_slides((Rectangle){ list.x + pad, y + 12, list.width - 2 * pad, 24 }, i, ui_hover(list));
            }
            y += head_h;
        }
        if (m->folder[0] && (!p || strcmp(p->folder, m->folder) || strcmp(p->section, m->section))) {
            if (y + sub_h > list.y && y < list.y + list.height) {
                ui_icon(ICON_FOLDER, (Rectangle){ list.x + pad, y + 7, 16, 16 }, T.muted);
                ui_text_in(F.small, m->folder, (Rectangle){ list.x + pad + 24, y, list.width - 2 * pad - 24 - 250, sub_h }, 0, T.muted);
                group_slides((Rectangle){ list.x + pad, y, list.width - 2 * pad, sub_h }, i, ui_hover(list));
            }
            y += sub_h;
        }
        Rectangle it = { list.x + pad - 8 + (m->folder[0] ? 16 : 0), y, list.width - 2 * pad + 16 - (m->folder[0] ? 16 : 0), row_h };
        y += row_h + 4;
        if (it.y + it.height < list.y || it.y > list.y + list.height) continue;
        bool visible = it.y >= list.y - 1 && it.y + it.height <= list.y + list.height + 1;
        file_row(it, m, visible, ui_hover(list));
    }
    ui_unclip();
}

/* ---- choosing recordings: to transcribe them together, or make one document of them */

static bool choosing;
static char chosen[RUN_MAX_VIDEOS][160];   // their keys
static int nchosen;
static CourseDocument add_to;              // the document they join, name "" for a new one

static bool in_document(const Recording *rec) {
    if (!add_to.name[0]) return false;
    char base[400];
    courses_recording_base(rec, base, sizeof(base));
    for (int i = 0; i < add_to.nlectures; i++) if (!strcmp(add_to.lectures[i], base)) return true;
    return false;
}

static void start_choosing(const CourseDocument *doc) {
    choosing = true;
    nchosen = 0;
    if (doc) add_to = *doc;
    else add_to.name[0] = '\0';
    menu_key[0] = del_key[0] = '\0';
    course_tab = 0;
}

int courses_selected(void) { return choosing ? nchosen : -1; }

static int chosen_at(const Recording *rec) {
    for (int i = 0; i < nchosen; i++) if (!strcmp(chosen[i], rec->key)) return i;
    return -1;
}

// The LaTeX of the notes a recording has already
static bool tex_of(const Recording *rec, char *out, int outlen) {
    NotePath paths[MAX_NOTES];
    int n = notes_of(rec, paths);
    for (int i = 0; i < n; i++) if (app_notes_tex(paths[i], out, (size_t)outlen)) return true;
    return false;
}

static bool can_choose(const Recording *rec) {
    if (in_document(rec)) return false;
    char tex[4096];
    return courses_recording_state(rec, NULL) != REC_NO_DOWNLOAD || tex_of(rec, tex, sizeof(tex));
}

static void choose(const Recording *rec, bool on) {
    int at = chosen_at(rec);
    if (on && at < 0 && can_choose(rec)) {
        if (nchosen == RUN_MAX_VIDEOS) toast(true, "At most 64 recordings at a time", NULL);
        else snprintf(chosen[nchosen++], sizeof(chosen[0]), "%s", rec->key);
    } else if (!on && at >= 0) {
        memmove(chosen[at], chosen[at + 1], (size_t)(nchosen - at - 1) * sizeof(chosen[0]));
        nchosen--;
    }
}

static void choosing_row(Rectangle it, const Recording *rec, bool hover, bool visible) {
    bool on = chosen_at(rec) >= 0, can = can_choose(rec);
    ui_rounded(it, 0.18f, on ? T.accent_soft : hover && can ? T.surface_hi : T.surface);
    Rectangle box = { it.x + 16, it.y + (it.height - 20) / 2, 20, 20 };
    ui_rounded(box, 0.3f, on ? T.accent : T.panel);
    if (on) ui_icon(ICON_CHECK, (Rectangle){ box.x + 3, box.y + 3, 14, 14 }, WHITE);
    else if (can) ui_rounded_lines(box, 0.3f, 1, T.muted);
    char tex[4096], date[48], line[128];
    bool notes = tex_of(rec, tex, sizeof(tex)), there = in_document(rec);
    float right = it.x + it.width - 14;
    if (notes || !can) {
        ui_text_in(F.small, there ? "In the document" : notes ? "Notes ready" : "Downloads are off", (Rectangle){ right - 120, it.y, 120, it.height }, 2, notes && !there ? T.success : T.faint);
        right -= 130;
    }
    fmt_date(rec->date, date, sizeof(date));
    snprintf(line, sizeof(line), "%s%s%s%s%s", rec->kind, rec->kind[0] && date[0] ? "  -  " : "", date, rec->duration[0] ? "  -  " : "", rec->duration);
    float x = it.x + 54;
    ui_text_in(F.small, line, (Rectangle){ x, it.y + 8, right - x, 20 }, 0, T.muted);
    ui_text_in(F.bold, rec->title, (Rectangle){ x, it.y + 28, right - x, 22 }, 0, can ? T.text : T.muted);
    if (hover && can) ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
    else if (hover && !there) ui_tooltip("The teacher turned off downloads of this recording, so it cannot be transcribed");
    if (ui_clicked(it, visible ? rec->title : NULL) && hover) choose(rec, !on);
}

// "Lectures 2026-10-22 to 2026-11-11", or the course book when they are all there
static void document_name(char *out, int outlen) {
    int first = 0, last = 0;
    bool all = true;
    for (int i = 0; i < CO.nrecs; i++) {
        const Recording *rec = &CO.recs[i];
        if (chosen_at(rec) < 0) {
            all &= !can_choose(rec);
            continue;
        }
        int d, m, y;
        if (sscanf(rec->date, "%d/%d/%d", &d, &m, &y) != 3) continue;
        int day = y * 10000 + m * 100 + d;
        if (!first || day < first) first = day;
        if (day > last) last = day;
    }
    if (all) snprintf(out, outlen, "%.130s - Course book", CO.courses[CO.open].name);
    else if (!first) snprintf(out, outlen, "Lectures");
    else {
        int n = snprintf(out, outlen, "Lectures %04d-%02d-%02d", first / 10000, first / 100 % 100, first % 100);
        if (last != first) snprintf(out + n, (size_t)(outlen - n), " to %04d-%02d-%02d", last / 10000, last / 100 % 100, last % 100);
    }
}

static long long recorded_at(const Recording *rec) {   // "19/11/2026 14:24" -> 202611191424, 0 without a date
    int d, m, y, h = 0, min = 0;
    return sscanf(rec->date, "%d/%d/%d %d:%d", &d, &m, &y, &h, &min) >= 3 ? (((y * 100LL + m) * 100 + d) * 100 + h) * 100 + min : 0;
}

static void hand_over_chosen(bool document) {
    app_form_course(CO.courses[CO.open].name);
    if (document) {
        A.opt_document = true;
        if (add_to.name[0]) {
            snprintf(A.doc_name, sizeof(A.doc_name), "%s", add_to.name);
            snprintf(A.output, sizeof(A.output), "%.*s", (int)(strrchr(add_to.pdf, '/') - add_to.pdf), add_to.pdf);
        } else {
            document_name(A.doc_name, sizeof(A.doc_name));
        }
    }
    // the earliest first: that is how they are fetched, transcribed and put in the document
    const Recording *order[RUN_MAX_VIDEOS];
    int n = 0;
    for (int i = 0; i < CO.nrecs && n < RUN_MAX_VIDEOS; i++) {
        const Recording *rec = &CO.recs[i];
        if (chosen_at(rec) < 0) continue;
        int k = n++;
        for (; k > 0 && recorded_at(order[k - 1]) > recorded_at(rec); k--) order[k] = order[k - 1];
        order[k] = rec;
    }
    for (int i = 0; i < n; i++) {
        const Recording *rec = order[i];
        char tex[4096];
        if (document && tex_of(rec, tex, sizeof(tex))) app_add_video(tex);   // written once: used as they are
        else courses_transcribe(rec);
    }
    app_save_settings();
    choosing = false;
    nchosen = 0;
    A.view = VIEW_NEW;
}

// Under the list: what to do with the chosen ones
static void choosing_bar(Rectangle r) {
    DrawRectangleRec(r, T.panel);
    DrawRectangleRec((Rectangle){ r.x, r.y, r.width, 1 }, T.border);
    float x = r.x + r.width - 16, y = r.y + (r.height - 34) / 2;
    char label[48];
    bool adding = add_to.name[0] != '\0';
    snprintf(label, sizeof(label), adding ? "Add to the document (%d)" : "One document (%d)", nchosen);
    float w = ui_measure(F.ui, label).x + 48;
    Rectangle one = { x -= w, y, w, 34 };
    if (ui_button(one, label, nchosen ? BTN_PRIMARY : BTN_SECONDARY, ICON_DOC) && nchosen) {
        hand_over_chosen(true);
        return;
    }
    if (ui_hover(one)) ui_tooltip("One PDF of these lectures, with chapters by topic. Notes that exist are used as they are");
    if (!adding) {
        w = ui_measure(F.ui, "Transcribe").x + 28;
        Rectangle each = { x -= w + 8, y, w, 34 };
        if (ui_button(each, "Transcribe", BTN_SECONDARY, ICON_NONE) && nchosen) {
            hand_over_chosen(false);
            return;
        }
        if (ui_hover(each)) ui_tooltip("Separate notes for each lecture");
    }
    if (ui_button((Rectangle){ x -= 78, y, 70, 34 }, "Cancel", BTN_GHOST, ICON_NONE)) {
        choosing = false;
        nchosen = 0;
    }
    if (x - r.x > 200) ui_text_in(F.ui, adding ? add_to.name : nchosen ? "" : "Click the lectures you want", (Rectangle){ r.x + 28, r.y, x - r.x - 36, r.height }, 0, T.muted);
}

/* ---- documents made from several lectures */

static CourseDocument docs[MAX_DOCS];
static int ndocs;
static float docs_scroll;

static void read_docs(void) {   // the folders are looked at every other second, and after a job
    static int course = -1;
    static double at;
    static bool was_running;
    if (course == CO.open && GetTime() - at < 2 && was_running == A.run.running) return;
    course = CO.open;
    at = GetTime();
    was_running = A.run.running;
    ndocs = courses_documents(CO.courses[CO.open].name, docs, MAX_DOCS);
}

// The document of the running job, when it is this course's
static const RunVideo *doc_being_made(void) {
    if (!A.run.running || strcmp(A.run_course, CO.courses[CO.open].name) != 0) return NULL;
    for (int i = 0; i < A.run.nvideos; i++) if (A.run.videos[i].document) return &A.run.videos[i];
    return NULL;
}

// From its table of contents as it is now (edited by hand, say): the LLM is not asked
static void build_again(const CourseDocument *d) {
    if (A.run.running) {
        toast(true, "A transcription is running: try again when it is done", NULL);
        return;
    }
    if (A.nvideos || A.start_waiting) {
        toast(true, "Lectures are waiting in New transcription: start or clear them first", NULL);
        return;
    }
    char output[PATH_LEN];
    snprintf(output, sizeof(output), "%s", A.output);
    bool same = !strcmp(A.course, CO.courses[CO.open].name);
    app_form_course(CO.courses[CO.open].name);
    snprintf(A.output, sizeof(A.output), "%.*s", (int)(strrchr(d->pdf, '/') - d->pdf), d->pdf);
    A.opt_document = true;
    snprintf(A.doc_name, sizeof(A.doc_name), "%s", d->name);
    if (!app_start_job()) toast(true, "%s", A.form_error);
    if (same) snprintf(A.output, sizeof(A.output), "%s", output);
}

static void document_row(Rectangle it, const CourseDocument *d, bool visible, bool in_list) {
    bool hover = ui_hover(it) && in_list;
    const RunVideo *run = doc_being_made();
    bool busy = run && !strcmp(run->base, d->name);
    ui_rounded(it, 0.15f, hover ? T.surface_hi : T.surface);
    Vector2 c = { it.x + 26, it.y + it.height / 2 };
    if (busy) ui_spinner(c, 8, T.accent);
    else ui_icon(ICON_DOC, (Rectangle){ c.x - 10, c.y - 10, 20, 20 }, hover ? T.accent : T.muted);

    float right = it.x + it.width - 10, by = it.y + (it.height - 30) / 2;
    static const struct { int icon; const char *name, *tip; } acts[] = {
        { ICON_FOLDER, "Show in Finder", "Show the PDF in Finder" },
        { ICON_REFRESH, "Build again", "Build it again from its chapters. The AI rewrites only those that changed" },
        { ICON_LIST, "Edit the chapters", "Edit its chapters (a text file), then build it again" },
        { ICON_PLUS, "Add lectures", "Add lectures to it" },
    };
    bool on_button = false;
    for (int i = 0; i < 4; i++) {
        Rectangle b = { right -= 34, by, 30, 30 };
        char name[320];
        snprintf(name, sizeof(name), "%s: %s", acts[i].name, d->name);
        on_button |= ui_hover(b);
        if (ui_icon_button(b, acts[i].icon, name, visible && !busy) && in_list) {
            if (i == 0) plat_reveal(d->pdf);
            else if (i == 1) build_again(d);
            else if (i == 2) plat_open(d->outline);
            else start_choosing(d);
        }
        if (ui_hover(b) && in_list) ui_tooltip(acts[i].tip);
    }

    float x = it.x + 54, w = right - 8 - x;
    char line[256], made[32], names[1200] = "";
    time_t t = (time_t)d->made;
    strftime(made, sizeof(made), "%d %b %Y", localtime(&t));
    ui_text_in(F.bold, d->name, (Rectangle){ x, it.y + 9, w, 22 }, 0, T.text);
    if (busy) snprintf(line, sizeof(line), "%s", run->label);
    else snprintf(line, sizeof(line), "%d lecture%s  -  %d chapter%s  -  %s", d->nlectures, d->nlectures == 1 ? "" : "s", d->nchapters,
                  d->nchapters == 1 ? "" : "s", made);
    ui_text_in(F.small, line, (Rectangle){ x, it.y + 31, w, 18 }, 0, busy ? T.accent_hi : T.muted);
    for (int i = 0; i < d->nlectures && strlen(names) + 320 < sizeof(names); i++) {
        size_t n = strlen(names);
        snprintf(names + n, sizeof(names) - n, "%s%s", i ? ",  " : "", d->lectures[i]);
    }
    ui_text_in(F.small, names, (Rectangle){ x, it.y + 49, w, 18 }, 0, T.faint);

    if (on_button) {   // the row must not take the press from its buttons
        if (visible) ui_register("item", d->name, NULL, it, true);
        return;
    }
    if (hover) {
        ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
        ui_tooltip("Open");
    }
    if (ui_clicked(it, visible ? d->name : NULL) && in_list) app_open(d->pdf, -1, -1, true);
}

static void draw_documents(Rectangle r, float top) {
    const float pad = 28, row_h = 76;
    Rectangle list = { r.x, top, r.width, r.y + r.height - top };
    const RunVideo *run = doc_being_made();
    bool fresh = run != NULL;   // a new one is on its way
    for (int i = 0; run && i < ndocs; i++) fresh &= strcmp(docs[i].name, run->base) != 0;
    if (!ndocs && !fresh) {
        ui_text_in(F.bold, "No documents yet", (Rectangle){ list.x, list.y + 30, list.width, 24 }, 1, T.text);
        ui_text_in(F.ui, "Choose some lectures, or all of them, and make one PDF with chapters by topic", (Rectangle){ list.x + 20, list.y + 56, list.width - 40, 22 }, 1, T.muted);
        if (CO.nrecs && ui_button((Rectangle){ list.x + list.width / 2 - 85, list.y + 92, 170, 34 }, "Choose lectures", BTN_PRIMARY, ICON_NONE)) start_choosing(NULL);
        return;
    }
    float y = list.y + 8 - scroll_area(list, &docs_scroll, (ndocs + fresh) * (row_h + 6) + 28);
    ui_clip(list);
    if (fresh) {
        Rectangle it = { list.x + pad - 8, y, list.width - 2 * pad + 16, row_h };
        ui_rounded(it, 0.15f, T.surface);
        ui_spinner((Vector2){ it.x + 26, it.y + it.height / 2 }, 8, T.accent);
        ui_text_in(F.bold, run->base, (Rectangle){ it.x + 54, it.y + 16, it.width - 70, 22 }, 0, T.text);
        ui_text_in(F.small, run->label, (Rectangle){ it.x + 54, it.y + 39, it.width - 70, 18 }, 0, T.accent_hi);
        if (ui_clicked(it, "Document being made") && ui_hover(list)) A.view = VIEW_NEW;
        y += row_h + 6;
    }
    for (int i = 0; i < ndocs; i++, y += row_h + 6) {
        Rectangle it = { list.x + pad - 8, y, list.width - 2 * pad + 16, row_h };
        if (it.y + it.height < list.y || it.y > list.y + list.height) continue;
        document_row(it, &docs[i], it.y >= list.y - 1 && it.y + it.height <= list.y + list.height + 1, ui_hover(list));
    }
    ui_unclip();
}

void courses_show_materials(void) {
    if (CO.open < 0) return;
    app_open_course(CO.open);
    course_tab = 1;
    choosing = false;
}

// "Stop all (5)", while several downloads of the course are under way. Returns the width it takes.
static float stop_all(float right, float top) {
    const char *course = CO.courses[CO.open].name;
    int busy = courses_busy(course);
    if (busy < 2) return 0;
    char label[48];
    snprintf(label, sizeof(label), "Stop all (%d)", busy);
    float w = ui_measure(F.ui, label).x + 48;
    Rectangle b = { right - w, top, w, 32 };
    if (ui_button(b, label, BTN_SECONDARY, ICON_X)) {
        courses_stop_all(course);
        A.start_waiting = false;
        toast(false, "Downloads stopped", NULL);
    }
    if (ui_hover(b)) ui_tooltip("Stop every download of this course. What is complete stays");
    return w + 8;
}

// "Recordings 37 | Materials 14 | Documents 2"
static float course_tabs(Rectangle r, float top) {
    float pad = 28, x = r.x + pad;
    read_docs();
    const char *names[3] = { "Recordings", "Materials", "Documents" };
    int counts[3] = { CO.nrecs, CO.nmaterials, ndocs };
    bool busy[3] = { CO.course_loading && CO.materials_loading == false && CO.nsources > 0, CO.materials_loading, doc_being_made() != NULL };
    bool narrow = r.width < 520;   // beside another tab
    for (int i = 0; i < 3; i++) {
        char label[64];
        snprintf(label, sizeof(label), narrow ? "%s" : "%s  %d", names[i], counts[i]);
        float w = ui_measure(F.bold, label).x + 28 + (busy[i] ? 18 : 0);
        Rectangle t = { x, top, w, 32 };
        bool on = course_tab == i, hover = ui_hover(t);
        ui_rounded(t, 0.5f, on ? T.accent_soft : hover ? T.surface : T.bg);
        ui_text_in(F.bold, label, (Rectangle){ t.x + 14, t.y, w - 28, t.height }, 0, on ? T.accent_hi : T.muted);
        if (busy[i]) ui_spinner((Vector2){ t.x + w - 18, t.y + 16 }, 5, T.accent);
        if (hover) ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
        if (ui_clicked(t, names[i])) {
            course_tab = i;
            if (i) choosing = false;
        }
        x += w + 8;
    }
    if (course_tab == 1 && CO.nmaterials > 0) {   // right side: the course's folder
        float rx = r.x + r.width - pad;
        char dir[2048];
        courses_course_dir(dir, sizeof(dir));
        int missing = 0;
        for (int i = 0; i < CO.nmaterials; i++)
            missing += CO.materials[i].file[0] && courses_material_state(&CO.materials[i], NULL) == MAT_REMOTE;
        if (ui_icon_button((Rectangle){ rx - 30, top + 1, 30, 30 }, ICON_FOLDER, "Show the course folder in Finder", DirectoryExists(dir)))
            plat_reveal(dir);
        rx -= 40;
        rx -= stop_all(rx, top);
        float w;
        if (missing || !courses_busy(CO.courses[CO.open].name)) {   // else they are on their way
            char label[48];
            snprintf(label, sizeof(label), missing ? "Download all (%d)" : "All downloaded", missing);
            w = ui_measure(F.ui, label).x + 48;
            if (ui_button((Rectangle){ rx - w, top, w, 32 }, label, BTN_SECONDARY, ICON_DOWNLOAD) && missing) courses_download_all();
            rx -= w + 10;
        }
        int pdfs = 0;
        for (int i = 0; i < CO.nmaterials; i++) pdfs += courses_is_slides(&CO.materials[i]);
        if (pdfs) {
            char use[48];
            snprintf(use, sizeof(use), "Use as slides (%d)", pdfs);
            w = ui_measure(F.ui, use).x + 48;
            Rectangle b = { rx - w, top, w, 32 };
            if (ui_button(b, use, BTN_SECONDARY, ICON_SLIDES)) {
                char slides[2048];
                courses_slides_dir(CO.courses[CO.open].name, slides, sizeof(slides));
                courses_fetch_slides();
                use_course_for_transcription(slides);
            }
            if (ui_hover(b)) ui_tooltip(CFG.stream_documents ? "Fetch the PDFs marked as slides for a new transcription (on demand: not kept)"
                                                             : "Download the PDFs marked as slides and use them in a new transcription");
        }
    }
    int queued = !strcmp(A.course, CO.courses[CO.open].name) ? A.nvideos : 0;
    float right = r.x + r.width - pad;
    if (course_tab == 0 && !choosing) right -= stop_all(right, top);
    if (course_tab == 0 && queued && !choosing && right - x > 170) {   // recordings handed to the form wait there
        char label[64];
        snprintf(label, sizeof(label), "Go to transcription (%d)", queued);
        float w = ui_measure(F.ui, label).x + 48;
        if (ui_button((Rectangle){ right - w, top, w, 32 }, label, BTN_PRIMARY, ICON_SPARK)) A.view = VIEW_NEW;
        right -= w + 8;
    }
    if (course_tab == 0 && CO.nrecs && !choosing && right - x > 84) {
        Rectangle b = { right - 84, top, 84, 32 };
        if (ui_button(b, "Select", BTN_SECONDARY, ICON_NONE)) start_choosing(NULL);
        if (ui_hover(b)) ui_tooltip("Choose several lectures: to transcribe them together, or make one document of them");
    }
    return top + 46;
}

static void draw_course(Rectangle r, float top) {
    float pad = 28;
    if (scrolled_course != CO.open) {
        course_scroll = files_scroll = docs_scroll = 0;
        scrolled_course = CO.open;
        choosing = false;
        nchosen = 0;
    }
    top = course_tabs(r, top);
    if (course_tab == 1) {
        menu_key[0] = del_key[0] = '\0';
        if (CO.course_error[0]) {
            ui_text_in(F.small, CO.course_error, (Rectangle){ r.x + pad, top - 8, r.width - 2 * pad, 18 }, 0, T.danger);
            top += 14;
        }
        draw_materials(r, top);
        return;
    }
    if (course_tab == 2) {
        menu_key[0] = del_key[0] = '\0';
        draw_documents(r, top);
        return;
    }
    if (CO.course_error[0]) {
        Rectangle e = { r.x + pad, top, r.width - 2 * pad, 36 };
        ui_rounded(e, 0.3f, (Color){ T.danger.r, T.danger.g, T.danger.b, 40 });
        ui_icon(ICON_X, (Rectangle){ e.x + 10, e.y + 10, 16, 16 }, T.danger);
        ui_text_in(F.ui, CO.course_error, (Rectangle){ e.x + 34, e.y, e.width - 140, e.height }, 0, T.text);
        if (!CO.course_loading && ui_button((Rectangle){ e.x + e.width - 92, e.y + 4, 84, 28 }, "Retry", BTN_SECONDARY, ICON_REFRESH))
            courses_reload();
        top += 46;
    }
    Rectangle list = { r.x, top, r.width, r.y + r.height - top };
    if (choosing) {
        list.height -= 54;
        if (inp_key_pressed(KEY_ESCAPE) && !ui_focused_label()[0]) choosing = false;
    }
    menu_seen = del_seen = false;
    const float row_h = 58, head_h = 44;
    float content = CO.nsources * head_h + CO.nrecs * (row_h + 4) + 20;
    float y = list.y - scroll_area(list, &course_scroll, content);

    if (CO.nsources == 0) {
        if (CO.course_loading) waiting_line((Rectangle){ list.x, list.y + 20, list.width, 30 }, "Looking for recordings on WeBeep...");
        else if (!CO.course_error[0] && !CO.need_sign_in)
            ui_text_in(F.ui, "This course page links no recordings", (Rectangle){ list.x, list.y + 20, list.width, 24 }, 1, T.muted);
        return;
    }
    ui_clip(list);
    for (int s = 0; s < CO.nsources; s++) {
        Source *src = &CO.sources[s];
        int n = 0;
        for (int i = 0; i < CO.nrecs; i++) n += CO.recs[i].source == s;
        if (y + head_h > list.y && y < list.y + list.height) {
            ui_text(F.bold, src->title, list.x + pad, y + 16, T.text);
            float tw = ui_measure(F.bold, src->title).x;
            char count[48];
            snprintf(count, sizeof(count), n == 1 ? "1 recording" : "%d recordings", n);
            if (src->loading) {
                ui_spinner((Vector2){ list.x + pad + tw + 18, y + 25 }, 6, T.accent);
                snprintf(count, sizeof(count), n ? "%d recordings, updating" : "reading the archive", n);
            } else if (src->failed) snprintf(count, sizeof(count), "%d recordings, could not update", n);
            ui_text(F.small, count, list.x + pad + tw + (src->loading ? 32 : 12), y + 18, src->failed ? T.danger : T.faint);
        }
        if (choosing && n && y + 8 >= list.y && y + head_h <= list.y + list.height) {   // all of this archive
            int on = 0, can = 0;
            for (int i = 0; i < CO.nrecs; i++) {
                if (CO.recs[i].source != s) continue;
                on += chosen_at(&CO.recs[i]) >= 0;
                can += can_choose(&CO.recs[i]);
            }
            bool every = on && on == can;
            char all[320];
            snprintf(all, sizeof(all), "%s: %s", every ? "Select none" : "Select all", src->title);
            Rectangle b = { list.x + list.width - pad - 90, y + 10, 90, 26 };
            ui_text_in(F.small, every ? "Select none" : "Select all", b, 2, ui_hover(b) ? T.text : T.accent_hi);
            if (ui_hover(b)) ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
            if (ui_clicked(b, all))
                for (int i = 0; i < CO.nrecs; i++) if (CO.recs[i].source == s && (every || can_choose(&CO.recs[i]))) choose(&CO.recs[i], !every);
        }
        y += head_h;
        for (int i = 0; i < CO.nrecs; i++) {
            Recording *rec = &CO.recs[i];
            if (rec->source != s) continue;
            Rectangle it = { list.x + pad - 8, y, list.width - 2 * pad + 16, row_h };
            y += row_h + 4;
            if (it.y + it.height < list.y || it.y > list.y + list.height) continue;
            bool hover = ui_hover(it) && ui_hover(list);
            bool visible = it.y >= list.y - 1 && it.y + it.height <= list.y + list.height + 1;
            if (choosing) {
                choosing_row(it, rec, hover, visible);
                continue;
            }
            bool on_button = recording_row(it, rec, hover, visible);
            if (hover && !on_button) {
                ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
                if (rec->size[0]) {
                    char tip[64];
                    snprintf(tip, sizeof(tip), "Play (%s)", rec->size);
                    ui_tooltip(tip);
                }
            }
            // the last widget to see a press owns it: the row must not take the press from its button
            if (on_button) {
                if (visible) ui_register("item", rec->title, NULL, it, true);
            } else if (ui_clicked(it, visible ? rec->title : NULL) && ui_hover(list)) {
                courses_play(rec);
            }
        }
    }
    ui_unclip();
    if (choosing) choosing_bar((Rectangle){ r.x, r.y + r.height - 54, r.width, 54 });
    draw_notes_menu(r);   // over the rows, and drawn last so that it owns its clicks
    draw_delete_confirm(r);
}

// The course list (the Courses view), or the open course's page (in its tab)
static void draw_page(Rectangle r, bool course) {
    DrawRectangleRec(r, T.bg);
    float pad = 28;
    Course *c = course ? &CO.courses[CO.open] : NULL;
    if (!course) menu_key[0] = del_key[0] = '\0';
    float tx;
    if (course) {
        tx = header(r, "", "");
        Rectangle back = { tx - 6, r.y + 20, 30, 30 };
        if (ui_icon_button(back, ICON_BACK, "All courses", true)) {   // the list; this tab stays
            A.view = VIEW_COURSES;
            return;
        }
        ui_text_in(F.title, c->name, (Rectangle){ back.x + 38, r.y + 18, r.width - (back.x + 38 - r.x) - 150, 34 }, 0, T.text);
        char sub[256];
        snprintf(sub, sizeof(sub), "%s%s%s", c->detail, c->detail[0] && c->year[0] ? "  -  " : "", c->year);
        // when the page was read, so that a list shown as saved is not taken for a fresh one
        long long age = CO.updated ? (long long)time(NULL) - CO.updated : -1;
        char when[64] = "";
        if (CO.course_loading) snprintf(when, sizeof(when), "updating...");
        else if (age >= 0 && age < 60) snprintf(when, sizeof(when), "updated just now");
        else if (age >= 0 && age < 3600) snprintf(when, sizeof(when), "updated %lld min ago", age / 60);
        else if (age >= 0 && age < 48 * 3600) snprintf(when, sizeof(when), "updated %lld h ago", age / 3600);
        else if (age >= 0) snprintf(when, sizeof(when), "updated %lld days ago", age / 86400);
        if (when[0]) snprintf(sub + strlen(sub), sizeof(sub) - strlen(sub), "%s%s", sub[0] ? "  -  " : "", when);
        ui_text_in(F.ui, sub, (Rectangle){ r.x + pad, r.y + 50, r.width - 2 * pad - 120, 20 }, 0, T.muted);
    } else {
        header(r, "Courses", CO.supported ? "Lecture recordings from WeBeep, played here without downloading them" : "");
    }
    if (!CO.supported) {
        centered_message(r, ICON_COURSES, "Courses are not available here yet",
                         "Signing in to WeBeep needs the embedded browser, which eLecTra has on macOS for now.", NULL);
        return;
    }
    if (!CO.signed_in) {
        draw_signed_out((Rectangle){ r.x, r.y + 80, r.width, r.height - 80 });
        return;
    }

    // top right: refresh and sign out
    float rx = r.x + r.width - pad;
    rx -= 96;
    if (ui_button((Rectangle){ rx, r.y + 20, 96, 30 }, "Sign out", BTN_GHOST, ICON_NONE)) {
        courses_sign_out();
        return;
    }
    rx -= 38;
    bool busy = course ? CO.course_loading : CO.loading;
    if (busy) ui_spinner((Vector2){ rx + 15, r.y + 35 }, 7, T.accent);
    else if (ui_icon_button((Rectangle){ rx, r.y + 20, 30, 30 }, ICON_REFRESH, course ? "Update the recordings" : "Update the course list", true)) {
        if (course) courses_reload();
        else courses_refresh(true);
    }

    float top = notice(r, r.y + 84);
    if (!course && CO.error[0] && !CO.loading) {
        ui_text_in(F.small, CO.error, (Rectangle){ r.x + pad, top - 6, r.width - 2 * pad, 18 }, 0, T.danger);
        top += 16;
    }
    if (course) draw_course(r, top);
    else draw_course_list(r, top);
}

void draw_courses_view(Rectangle r) { draw_page(r, false); }

void draw_course_tab(Rectangle r, const CourseTab *t) {
    if (CO.open < 0 || CO.courses[CO.open].id != t->id) {   // signed out, or no longer in the list
        DrawRectangleRec(r, T.bg);
        centered_message(r, ICON_COURSES, t->name, "This course is not in your course list now.",
                         "Sign in to WeBeep in Courses to see it again.");
        return;
    }
    draw_page(r, true);
}
