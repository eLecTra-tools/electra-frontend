// commands.c - The scripting command language: every UI operation, state queries and assertions
//
// Commands come from control.c (script files, stdin, Unix socket), one per frame.
// Each reply is a single JSON line: {"ok":true,"cmd":"...",...} or {"ok":false,...,"error":"..."}.
// Commands that need time (clicks, waits, screenshots) keep running across frames.
#include "app.h"
#include "config.h"
#include "courses.h"
#include "control.h"
#include "input.h"
#include "links.h"
#include "platform.h"
#include "script.h"
#include "setup.h"
#include "update.h"
#include "ui.h"

#include "raylib.h"
#include "rlgl.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

enum { C_OK, C_ERR, C_WAIT };
typedef int (*CmdFn)(SB *out);

static struct {
    bool active;
    int client;
    const char *name;
    CmdFn fn;
    char store[8192];
    char *argv[64];
    int argc;
    int phase, frames;
    double t0;
    Vector2 target;          // where an injected click landed
    char shot_path[2048];
    bool shot_req, shot_done;
    int settle;              // frames left before the reply is sent
    SB result;               // reply body kept while settling
    int shot_w, shot_h;
} P;

static bool quit_req;
static int exit_code;
static int failures;

static const char *arg(int i) { return i < P.argc ? P.argv[i] : ""; }
static bool has_arg(int i) { return i < P.argc; }

static bool parse_double(const char *s, double *v) {
    char *end;
    *v = strtod(s, &end);
    return end != s && *end == '\0';
}

static void abs_path(const char *in, char *out, int outlen) {
    const char *home = getenv("HOME");
    char cwd[PATH_LEN];
    if (in[0] == '~' && home) snprintf(out, outlen, "%s%s", home, in + 1);
    else if (in[0] == '/' || !getcwd(cwd, sizeof(cwd))) snprintf(out, outlen, "%s", in);
    else snprintf(out, outlen, "%s/%s", cwd, in);
    char real[PATH_MAX];
    if (realpath(out, real)) snprintf(out, outlen, "%s", real);
}

static int fail(SB *out, const char *msg) {
    sb_puts(out, msg);
    return C_ERR;
}

static double timeout_arg(int i, double def) {
    double t;
    return has_arg(i) && parse_double(arg(i), &t) ? t : def;
}

static bool timed_out(double seconds) { return GetTime() - P.t0 > seconds; }

/* ================================================================ state */

static const char *view_name(void) {
    return A.view == VIEW_NEW ? "new" : A.view == VIEW_COURSES ? "courses" : A.view == VIEW_SETTINGS ? "settings" : "library";
}

static void courses_json(SB *sb) {
    sb_printf(sb, "{\"supported\":%s,\"signed_in\":%s,\"need_sign_in\":%s,\"loading\":%s,\"error\":", CO.supported ? "true" : "false",
              CO.signed_in ? "true" : "false", CO.need_sign_in ? "true" : "false", CO.loading ? "true" : "false");
    sb_json_str(sb, CO.error);
    sb_printf(sb, ",\"count\":%d,\"open\":", CO.ncourses);
    sb_json_str(sb, CO.open >= 0 ? CO.courses[CO.open].name : "");
    sb_printf(sb, ",\"course_loading\":%s,\"sources\":%d,\"recordings\":%d,\"opening\":%s", CO.course_loading ? "true" : "false",
              CO.nsources, CO.nrecs, CO.opening[0] ? "true" : "false");
    sb_printf(sb, ",\"materials\":%d,\"downloads\":%d}", CO.nmaterials, courses_downloads_active());
}

static const char *tab_kind(const Tab *t) {
    return t->kind == TAB_PDF ? "pdf" : t->kind == TAB_VIDEO ? "video" : t->kind == TAB_COURSE ? "course" : "loading";
}

static void tab_json(SB *sb, int i) {
    Tab *t = &A.tabs[i];
    sb_printf(sb, "{\"index\":%d,\"kind\":", i + 1);
    sb_json_str(sb, tab_kind(t));
    sb_puts(sb, ",\"title\":");
    sb_json_str(sb, app_tab_title(t));
    sb_puts(sb, ",\"path\":");
    sb_json_str(sb, app_tab_path(t));
    sb_printf(sb, ",\"active\":%s", i == A.active ? "true" : "false");
    if (t->kind == TAB_PDF) {
        sb_printf(sb, ",\"page\":%d,\"pages\":%d,\"zoom\":", pdf_current_page(t->pdf) + 1, pdf_page_count(t->pdf));
        sb_json_num(sb, pdf_zoom(t->pdf));
        sb_printf(sb, ",\"fit\":%s,\"busy\":%s,\"scroll\":", pdf_is_fit_width(t->pdf) ? "true" : "false",
                  pdf_busy(t->pdf) ? "true" : "false");
        sb_json_num(sb, pdf_scroll(t->pdf));
        sb_puts(sb, ",\"tex_mb\":");
        sb_json_num(sb, pdf_texture_bytes(t->pdf) / 1048576.0);
    } else if (t->kind == TAB_LOADING) {
        sb_puts(sb, ",\"error\":");
        sb_json_str(sb, t->pending->error);
    } else if (t->kind == TAB_COURSE) {
        sb_printf(sb, ",\"course\":%d", t->course->id);
    } else {
        Video *v = t->video;
        sb_puts(sb, ",\"time\":");
        sb_json_num(sb, video_time(v));
        sb_puts(sb, ",\"duration\":");
        sb_json_num(sb, video_duration(v));
        sb_printf(sb, ",\"playing\":%s,\"seeking\":%s,\"audio\":%s,\"width\":%d,\"height\":%d,\"volume\":",
                  video_playing(v) ? "true" : "false", video_seeking(v) ? "true" : "false",
                  video_has_audio(v) ? "true" : "false", video_width(v), video_height(v));
        sb_json_num(sb, video_volume(v));
        sb_puts(sb, ",\"speed\":");
        sb_json_num(sb, video_speed(v));
    }
    sb_puts(sb, "}");
}

static const char *job_state(void) {
    Runner *r = &A.run;
    if (!r->started) return "idle";
    if (r->running) return r->cancelled ? "cancelling" : "running";
    if (r->cancelled) return "cancelled";
    return (r->exit_code == 0 && runner_count(r, RV_FAILED) == 0) ? "finished" : "failed";
}

static void job_json(SB *sb) {
    Runner *r = &A.run;
    sb_puts(sb, "{\"state\":");
    sb_json_str(sb, job_state());
    sb_printf(sb, ",\"exit\":%d,\"done\":%d,\"failed\":%d,\"elapsed\":", r->exit_code, runner_count(r, RV_DONE),
              runner_count(r, RV_FAILED));
    sb_json_num(sb, r->started ? (r->running ? GetTime() : r->t_end) - r->t_start : 0);
    sb_puts(sb, ",\"out_dir\":");
    sb_json_str(sb, r->out_dir);
    sb_puts(sb, ",\"videos\":[");
    static const char *st[] = { "pending", "running", "done", "failed" };
    for (int i = 0; i < r->nvideos; i++) {
        RunVideo *v = &r->videos[i];
        sb_puts(sb, i ? ",{\"name\":" : "{\"name\":");
        sb_json_str(sb, v->base);
        sb_printf(sb, ",\"status\":\"%s\",\"stage\":%d,\"label\":", st[v->status], v->stage);
        sb_json_str(sb, v->label);
        sb_puts(sb, "}");
    }
    sb_printf(sb, "],\"log_lines\":%d}", runner_line_count(r));
}

static const char *awake_name(void) {
    int l = plat_awake_level();
    return l == AWAKE_DISPLAY ? "display" : l == AWAKE_SYSTEM ? "system" : "none";
}

static void state_json(SB *sb) {
    sb_puts(sb, "{\"view\":");
    sb_json_str(sb, view_name());
    sb_printf(sb, ",\"awake\":\"%s\"", awake_name());
    Vector2 pos = GetWindowPosition();
    sb_printf(sb, ",\"sidebar\":%s,\"window\":{\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d,\"dpi\":", A.sidebar_open ? "true" : "false",
              (int)pos.x, (int)pos.y, GetScreenWidth(), GetScreenHeight());
    sb_json_num(sb, A.dpi);
    sb_printf(sb, ",\"refresh\":%d", GetMonitorRefreshRate(GetCurrentMonitor()));
    float sum = 0, worst = 0;
    int n = A.frame_i < 120 ? A.frame_i : 120;
    for (int i = 0; i < n; i++) {
        sum += A.frame_ms[i];
        worst = fmaxf(worst, A.frame_ms[i]);
    }
    sb_puts(sb, ",\"frame_ms\":");
    sb_json_num(sb, n ? sum / n : 0);
    sb_puts(sb, ",\"frame_ms_max\":");
    sb_json_num(sb, worst);
    sb_puts(sb, "},\"library\":{\"path\":");
    sb_json_str(sb, A.library);
    sb_printf(sb, ",\"count\":%d,\"entries\":[", A.nlib);
    for (int i = 0; i < A.nlib && i < 100; i++) {
        if (i) sb_puts(sb, ",");
        sb_json_str(sb, A.lib[i].name);
    }
    sb_printf(sb, "]},\"tabs\":[");
    for (int i = 0; i < A.ntabs; i++) {
        if (i) sb_puts(sb, ",");
        tab_json(sb, i);
    }
    sb_printf(sb, "],\"active\":%d,\"history\":%d,\"form\":{\"course\":", A.ntabs ? A.active + 1 : 0, A.nhist);
    sb_json_str(sb, A.course);
    sb_puts(sb, ",\"slides\":");
    sb_json_str(sb, A.slides);
    sb_puts(sb, ",\"output\":");
    sb_json_str(sb, A.output);
    sb_puts(sb, ",\"electra\":");
    sb_json_str(sb, A.electra);
    sb_printf(sb, ",\"force\":%s,\"force_latex\":%s,\"skip_latex\":%s,\"sequential\":%s,\"denoise\":%s,\"videos\":[",
              A.opt_force ? "true" : "false", A.opt_force_latex ? "true" : "false", A.opt_skip_latex ? "true" : "false",
              A.opt_sequential ? "true" : "false", A.opt_denoise ? "true" : "false");
    for (int i = 0; i < A.nvideos; i++) {
        if (i) sb_puts(sb, ",");
        sb_json_str(sb, A.videos[i]);
    }
    sb_puts(sb, "],\"error\":");
    sb_json_str(sb, A.form_error);
    sb_puts(sb, "},\"job\":");
    job_json(sb);
    sb_puts(sb, ",\"toast\":");
    sb_json_str(sb, GetTime() < A.toast_until ? A.toast : "");
    sb_puts(sb, ",\"tooltip\":");
    sb_json_str(sb, ui_tooltip_text());
    sb_puts(sb, ",\"focus\":");
    sb_json_str(sb, ui_focused_label());
    sb_printf(sb, ",\"dialog\":%s,\"llm\":", plat_dialog_busy() ? "true" : "false");
    sb_json_str(sb, A.llm);
    sb_puts(sb, ",\"courses\":");
    courses_json(sb);
    sb_printf(sb, ",\"widgets\":%d}", ui_widget_count());
}

// Flat values for `get` and `expect`
static bool state_value(const char *key, char *out, int len) {
    Tab *t = app_active_tab();
    char as_active[128];
    if (!strcmp(key, "beside")) return snprintf(out, len, "%s", !app_beside_tab() ? "" : A.beside_left ? "left" : "right"), true;
    if (!strncmp(key, "beside.", 7)) {   // beside.title, beside.page...: as active.*, of the tab beside
        if (!(t = app_beside_tab())) return out[0] = '\0', true;
        snprintf(as_active, sizeof(as_active), "active.%s", key + 7);
        key = as_active;
    }
    Runner *r = &A.run;
#define OUT(...) (snprintf(out, len, __VA_ARGS__), true)
    if (!strcmp(key, "view")) return OUT("%s", view_name());
    if (!strcmp(key, "sidebar")) return OUT("%s", A.sidebar_open ? "true" : "false");
    if (!strcmp(key, "space")) return OUT("%s", A.spaces[A.space].name);   // the group of tabs shown
    if (!strcmp(key, "spaces")) return OUT("%d", A.nspaces);
    if (!strcmp(key, "tabs")) return OUT("%d", A.ntabs);
    if (!strncmp(key, "tab.", 4)) {   // the title of the nth tab in the bar, "" if none
        int n = atoi(key + 4);
        return OUT("%s", n >= 1 && n <= A.ntabs ? app_tab_title(&A.tabs[n - 1]) : "");
    }
    if (!strcmp(key, "history")) return OUT("%d", A.nhist);
    if (!strcmp(key, "setup")) {   // the bundled electra's download
        static const char *st[] = { "none", "checking", "needed", "running", "failed", "ready" };
        return OUT("%s", st[setup_state()]);
    }
    if (!strcmp(key, "update")) {
        static const char *st[] = { "none", "checking", "current", "unknown", "available", "running", "failed", "ready" };
        return OUT("%s", st[update_state()]);
    }
    if (!strncmp(key, "widget.", 7)) {   // the value of the last frame's widget with this label, "" if none
        for (int i = 0; i < ui_widget_count(); i++)
            if (!strcmp(ui_widget(i)->label, key + 7)) return OUT("%s", ui_widget(i)->value);
        return OUT("%s", "");
    }
    if (!strcmp(key, "find.open")) return OUT("%s", A.find_open ? "true" : "false");
    if (!strncmp(key, "find.", 5)) {   // the search of the active PDF: count, current (1-based), done
        Tab *ft = app_active_tab();
        int cur = 0, count = 0;
        bool done = true;
        if (ft && ft->kind == TAB_PDF) pdf_find_status(ft->pdf, &cur, &count, &done);
        if (!strcmp(key, "find.count")) return OUT("%d", count);
        if (!strcmp(key, "find.current")) return OUT("%d", cur);
        if (!strcmp(key, "find.done")) return OUT("%s", done ? "true" : "false");
    }
    if (!strcmp(key, "awake")) return OUT("%s", awake_name());   // what keeps the computer from idle sleep
    if (!strcmp(key, "window.w")) return OUT("%d", GetScreenWidth());
    if (!strcmp(key, "window.h")) return OUT("%d", GetScreenHeight());
    if (!strcmp(key, "library.path")) return OUT("%s", A.library);
    if (!strcmp(key, "library.count")) return OUT("%d", A.nlib);
    if (!strcmp(key, "toast")) return OUT("%s", GetTime() < A.toast_until ? A.toast : "");
    if (!strcmp(key, "popup")) return OUT("%s", A.popup_title[0] ? A.popup : "");
    if (!strcmp(key, "tooltip")) return OUT("%s", ui_tooltip_text());
    if (!strcmp(key, "focus")) return OUT("%s", ui_focused_label());
    if (!strcmp(key, "widgets")) return OUT("%d", ui_widget_count());
    if (!strcmp(key, "form.course")) return OUT("%s", A.course);
    if (!strcmp(key, "form.slides")) return OUT("%s", A.slides);
    if (!strcmp(key, "form.output")) return OUT("%s", A.output);
    if (!strcmp(key, "form.videos")) return OUT("%d", A.nvideos);
    if (!strcmp(key, "form.lectures")) {   // their file names, in the order they are transcribed
        out[0] = '\0';
        for (int i = 0; i < A.nvideos; i++) {
            const char *b = strrchr(A.videos[i], '/');
            size_t n = strlen(out);
            snprintf(out + n, (size_t)len - n, "%s%s", i ? ", " : "", b ? b + 1 : A.videos[i]);
        }
        return true;
    }
    if (!strcmp(key, "form.video")) return OUT("%s", A.nvideos ? A.videos[A.nvideos - 1] : "");   // the last added
    if (!strcmp(key, "form.document")) return OUT("%s", A.opt_document ? A.doc_name : "");
    if (!strcmp(key, "form.waiting")) return OUT("%s", A.start_waiting ? "true" : "false");
    if (!strcmp(key, "llm")) return OUT("%s", A.llm);   // as the status bar shows it
    if (!strcmp(key, "config.recordings")) return OUT("%s", CFG.stream_recordings ? "stream" : "download");
    if (!strcmp(key, "config.documents")) return OUT("%s", CFG.stream_documents ? "stream" : "download");
    if (!strcmp(key, "config.llm")) return OUT("%s", CFG.llm_cli);
    if (!strcmp(key, "config.llm_model")) return OUT("%s", CFG.llm_model);
    if (!strcmp(key, "config.llm_effort")) return OUT("%s", CFG.llm_effort);
    if (!strcmp(key, "config.llm_command")) return OUT("%s", CFG.llm_command);
    if (!strcmp(key, "config.llm_mode")) return OUT("%s", CFG.llm_mode);
    if (!strcmp(key, "form.command")) {
        app_command_preview(out, (size_t)len);
        return true;
    }
    if (!strcmp(key, "form.error")) return OUT("%s", A.form_error);
    if (!strcmp(key, "job.state")) return OUT("%s", job_state());
    if (!strcmp(key, "job.exit")) return OUT("%d", r->exit_code);
    if (!strcmp(key, "job.done")) return OUT("%d", runner_count(r, RV_DONE));
    if (!strcmp(key, "job.failed")) return OUT("%d", runner_count(r, RV_FAILED));
    if (!strcmp(key, "job.videos")) return OUT("%d", r->nvideos);
    if (!strcmp(key, "courses.signed_in")) return OUT("%s", CO.signed_in ? "true" : "false");
    if (!strcmp(key, "courses.signing_in")) return OUT("%s", CO.signing_in ? "true" : "false");
    if (!strcmp(key, "courses.need_sign_in")) return OUT("%s", CO.need_sign_in ? "true" : "false");
    if (!strcmp(key, "courses.loading")) return OUT("%s", CO.loading || CO.course_loading ? "true" : "false");
    if (!strcmp(key, "courses.error")) return OUT("%s", CO.open >= 0 ? CO.course_error : CO.error);
    if (!strcmp(key, "courses.count")) return OUT("%d", CO.ncourses);
    if (!strcmp(key, "courses.open")) return OUT("%s", CO.open >= 0 ? CO.courses[CO.open].name : "");
    if (!strcmp(key, "courses.updated")) return OUT("%s", CO.open >= 0 && CO.updated ? "true" : "false");
    if (!strcmp(key, "courses.sources")) return OUT("%d", CO.nsources);
    if (!strcmp(key, "courses.recordings")) return OUT("%d", CO.nrecs);
    if (!strcmp(key, "courses.slides")) {   // the PDFs used as slides
        int n = 0;
        for (int i = 0; i < CO.nmaterials; i++) n += courses_is_slides(&CO.materials[i]);
        return OUT("%d", n);
    }
    if (!strcmp(key, "courses.selected")) return OUT("%d", courses_selected());
    if (!strcmp(key, "courses.opening")) return OUT("%s", CO.opening[0] ? "true" : "false");
    if (!strcmp(key, "courses.materials")) return OUT("%d", CO.nmaterials);
    if (!strcmp(key, "clipboard")) return OUT("%s", app_copied_text());
    if (!strncmp(key, "remote:", 7)) {   // where a file that is not on this Mac would come from
        static const char *kinds[] = { "none", "stream", "recording", "file" };
        RemoteFile rf;
        courses_find_remote(key + 7, A.space ? A.spaces[A.space].name : "", &rf);
        return OUT("%s %s", kinds[rf.kind], rf.kind == REMOTE_RECORDING ? rf.key : rf.url);
    }
    if (!strcmp(key, "courses.busy")) return OUT("%d", CO.open >= 0 ? courses_busy(CO.courses[CO.open].name) : 0);
    if (!strcmp(key, "courses.downloads")) return OUT("%d", courses_downloads_active());
    if (!strncmp(key, "active.", 7)) {
        const char *k = key + 7;
        if (!strcmp(k, "index")) return OUT("%d", t ? A.active + 1 : 0);
        if (!t) return OUT("%s", "");
        if (!strcmp(k, "kind")) return OUT("%s", tab_kind(t));
        if (!strcmp(k, "error")) return OUT("%s", t->kind == TAB_LOADING ? t->pending->error : "");
        if (!strcmp(k, "title")) return OUT("%s", app_tab_title(t));
        if (!strcmp(k, "path")) return OUT("%s", app_tab_path(t));
        if (t->kind == TAB_PDF) {
            if (!strcmp(k, "page")) return OUT("%d", pdf_current_page(t->pdf) + 1);
            if (!strcmp(k, "pages")) return OUT("%d", pdf_page_count(t->pdf));
            if (!strcmp(k, "zoom")) return OUT("%.4f", pdf_zoom(t->pdf));
            if (!strcmp(k, "fit")) return OUT("%s", pdf_is_fit_width(t->pdf) ? "true" : "false");
            if (!strcmp(k, "scroll")) return OUT("%.1f", pdf_scroll(t->pdf));
            if (!strcmp(k, "scroll_x")) return OUT("%.1f", pdf_scroll_x(t->pdf));
            if (!strcmp(k, "busy")) return OUT("%s", pdf_busy(t->pdf) ? "true" : "false");
            if (!strcmp(k, "selection")) {
                char *sel = pdf_selection_text(t->pdf);
                int r = OUT("%s", sel ? sel : "");
                free(sel);
                return r;
            }
            if (!strcmp(k, "tex_mb")) return OUT("%.1f", pdf_texture_bytes(t->pdf) / 1048576.0);
        } else if (t->kind == TAB_VIDEO) {
            if (!strcmp(k, "time")) return OUT("%.3f", video_time(t->video));
            if (!strcmp(k, "duration")) return OUT("%.3f", video_duration(t->video));
            if (!strcmp(k, "playing")) return OUT("%s", video_playing(t->video) ? "true" : "false");
            if (!strcmp(k, "seeking")) return OUT("%s", video_seeking(t->video) ? "true" : "false");
            if (!strcmp(k, "volume")) return OUT("%.2f", video_volume(t->video));
            if (!strcmp(k, "speed")) return OUT("%g", video_speed(t->video));
            if (!strcmp(k, "voice")) return OUT("%d", video_voice(t->video));
            if (!strcmp(k, "failed")) return OUT("%s", video_failed(t->video) ? "true" : "false");
            if (!strcmp(k, "buffering")) return OUT("%s", video_buffering(t->video) ? "true" : "false");
            {   // the network: seconds read ahead, waits for data, stalled connections, resumes
                VDecStats st;
                int stops;
                video_stats(t->video, &st, &stops);
                if (!strcmp(k, "buffered")) return OUT("%.1f", st.ahead);
                if (!strcmp(k, "stops")) return OUT("%d", stops);
                if (!strcmp(k, "stalls")) return OUT("%d", st.stalls);
                if (!strcmp(k, "reopens")) return OUT("%d", st.reopens);
            }
            if (!strcmp(k, "region_pick")) return OUT("%s", t->zoom_pick ? "true" : "false");
            if (!strcmp(k, "region_enhance")) return OUT("%s", A.zoom_enhance ? "true" : "false");
            if (!strcmp(k, "region_split")) return OUT("%.3f", A.zoom_split);   // the video's share of the width
            if (!strcmp(k, "region")) {   // the zoomed region shown, as 0..1 of the frame: "x y w h"
                if (!t->zoom_on) return OUT("%s", "");
                char z[96];
                snprintf(z, sizeof(z), "%.3f %.3f %.3f %.3f", t->zoom.x, t->zoom.y, t->zoom.width, t->zoom.height);
                return OUT("%s", z);
            }
        }
        return OUT("%s", "");
    }
#undef OUT
    return false;
}

/* ================================================================ widgets & input helpers */

static const UIWidget *find_widget(const char *label, int *index) {
    char kind[16] = "";
    const char *colon = strchr(label, ':');
    // "kind:label" restricts the search, e.g. button:Open or field:Course
    if (colon && colon - label < (int)sizeof(kind)) {
        static const char *kinds[] = { "button", "icon", "checkbox", "field", "item", "link", "slider", NULL };
        for (int i = 0; kinds[i]; i++) {
            if ((size_t)(colon - label) == strlen(kinds[i]) && !strncasecmp(label, kinds[i], colon - label)) {
                snprintf(kind, sizeof(kind), "%s", kinds[i]);
                label = colon + 1;
                break;
            }
        }
    }
    const UIWidget *partial = NULL;
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < ui_widget_count(); i++) {
            const UIWidget *w = ui_widget(i);
            if (kind[0] && strcmp(w->kind, kind) != 0) continue;
            if (pass == 0 && !strcasecmp(w->label, label)) {
                if (index) *index = i;
                return w;
            }
            if (pass == 1 && !partial && strcasestr(w->label, label)) {
                partial = w;
                if (index) *index = i;
            }
        }
    }
    return partial;
}

static void widget_json(SB *sb, const UIWidget *w) {
    sb_puts(sb, "{\"kind\":");
    sb_json_str(sb, w->kind);
    sb_puts(sb, ",\"label\":");
    sb_json_str(sb, w->label);
    if (w->value[0] || !strcmp(w->kind, "field")) {
        sb_puts(sb, ",\"value\":");
        sb_json_str(sb, w->value);
    }
    sb_printf(sb, ",\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d,\"enabled\":%s}", (int)w->rect.x, (int)w->rect.y,
              (int)w->rect.width, (int)w->rect.height, w->enabled ? "true" : "false");
}

// Shared tail for input commands: wait until the injected frames are consumed, then two more frames
static int wait_input(SB *out) {
    if (P.phase == 1) {
        if (!inp_queue_empty()) return C_WAIT;
        P.phase = 2;
        P.frames = 2;
    }
    if (P.phase == 2 && P.frames-- > 0) return C_WAIT;
    sb_printf(out, ",\"x\":%d,\"y\":%d", (int)P.target.x, (int)P.target.y);
    return C_OK;
}

static Rectangle main_center_rect(void) { return A.main_rect; }

/* ================================================================ commands */

static int c_help(SB *out);

static int c_state(SB *out) {
    sb_puts(out, ",\"state\":");
    state_json(out);
    return C_OK;
}

static int c_get(SB *out) {
    char v[PATH_LEN];
    if (!has_arg(1)) return fail(out, "usage: get <key>");
    if (!state_value(arg(1), v, sizeof(v))) return fail(out, "unknown key");
    sb_puts(out, ",\"key\":");
    sb_json_str(out, arg(1));
    sb_puts(out, ",\"value\":");
    sb_json_str(out, v);
    return C_OK;
}

static int c_expect(SB *out) {
    if (P.argc != 4) return fail(out, "usage: expect <key> <op> <value>   (op: == != < <= > >= ~)");
    char v[PATH_LEN];
    if (!state_value(arg(1), v, sizeof(v))) return fail(out, "unknown key");
    bool valid;
    bool ok = script_compare(v, arg(2), arg(3), &valid);
    if (!valid) return fail(out, "invalid operator");
    sb_puts(out, ",\"key\":");
    sb_json_str(out, arg(1));
    sb_puts(out, ",\"value\":");
    sb_json_str(out, v);
    if (ok) return C_OK;
    failures++;
    sb_clear(out);
    sb_printf(out, "expected %s %s %s, got '%s'", arg(1), arg(2), arg(3), v);
    return C_ERR;
}

static int c_widgets(SB *out) {
    sb_puts(out, ",\"widgets\":[");
    int n = 0;
    for (int i = 0; i < ui_widget_count(); i++) {
        const UIWidget *w = ui_widget(i);
        if (has_arg(1) && !strcasestr(w->label, arg(1)) && strcasecmp(w->kind, arg(1)) != 0) continue;
        if (n++) sb_puts(out, ",");
        widget_json(out, w);
    }
    sb_puts(out, "]");
    return C_OK;
}

// The point a pointer command acts on: <x> <y> or the center of the widget matching <label>.
// Returns C_OK with P.target set, C_WAIT while the widget may still appear, or a failure.
static int pointer_target(SB *out, const char *usage) {
    double x, y;
    if (P.argc == 3 && parse_double(arg(1), &x) && parse_double(arg(2), &y)) {
        P.target = (Vector2){ (float)x, (float)y };
        return C_OK;
    }
    if (!has_arg(1)) return fail(out, usage);
    const UIWidget *w = find_widget(arg(1), NULL);
    if (!w && !timed_out(2)) return C_WAIT;   // it may appear in the next frames
    if (!w) return fail(out, "no widget matches that label (see `widgets`)");
    if (!w->enabled) return fail(out, "widget is disabled");
    P.target = (Vector2){ w->rect.x + w->rect.width / 2, w->rect.y + w->rect.height / 2 };
    return C_OK;
}

// click, dblclick and press: `clicks` full clicks, or 0 for a press held until `release`
static int pointer_cmd(SB *out, int clicks, const char *usage) {
    if (P.phase == 0) {
        int r = pointer_target(out, usage);
        if (r != C_OK) return r;
        if (clicks == 0) inp_inject_press(P.target);
        for (int i = 0; i < clicks; i++) inp_inject_click(P.target, MOUSE_BUTTON_LEFT);
        P.phase = 1;
        return C_WAIT;
    }
    return wait_input(out);
}

static int c_click(SB *out) { return pointer_cmd(out, 1, "usage: click <label> | click <x> <y>"); }
static int c_dblclick(SB *out) { return pointer_cmd(out, 2, "usage: dblclick <label> | dblclick <x> <y>"); }
static int c_press(SB *out) { return pointer_cmd(out, 0, "usage: press <label> | press <x> <y>"); }

static int c_release(SB *out) {
    if (P.phase == 0) {
        inp_inject_release();
        P.target = inp_mouse();
        P.phase = 1;
        return C_WAIT;
    }
    return wait_input(out);
}

static int c_move(SB *out) {
    if (P.phase == 0) {
        double x, y;
        if (P.argc == 3 && parse_double(arg(1), &x) && parse_double(arg(2), &y)) P.target = (Vector2){ (float)x, (float)y };
        else {
            if (!has_arg(1)) return fail(out, "usage: move <x> <y> | move <label>");
            const UIWidget *w = find_widget(arg(1), NULL);
            if (!w && !timed_out(2)) return C_WAIT;
            if (!w) return fail(out, "no widget matches that label (see `widgets`)");
            P.target = (Vector2){ w->rect.x + w->rect.width / 2, w->rect.y + w->rect.height / 2 };
        }
        inp_inject_move(P.target);
        P.phase = 1;
        return C_WAIT;
    }
    if (!timed_out(0.5)) return C_WAIT;   // hold still long enough for tooltips to appear (0.35 s)
    return wait_input(out);
}

static int c_drag(SB *out) {
    if (P.phase == 0) {
        double c[4];
        for (int i = 0; i < 4; i++) {
            if (!parse_double(arg(i + 1), &c[i])) return fail(out, "usage: drag <x1> <y1> <x2> <y2>");
        }
        P.target = (Vector2){ (float)c[2], (float)c[3] };
        inp_inject_drag((Vector2){ (float)c[0], (float)c[1] }, P.target, 12);
        P.phase = 1;
        return C_WAIT;
    }
    return wait_input(out);
}

static int c_scroll(SB *out) {
    if (P.phase == 0) {
        double dy = -3, x, y;
        if (has_arg(1) && !parse_double(arg(1), &dy)) return fail(out, "usage: scroll [notches] [x y]   (negative = down)");
        Rectangle m = main_center_rect();
        P.target = (Vector2){ m.x + m.width / 2, m.y + m.height / 2 };
        if (P.argc == 4 && parse_double(arg(2), &x) && parse_double(arg(3), &y)) P.target = (Vector2){ (float)x, (float)y };
        inp_inject_wheel(P.target, (float)dy);
        P.phase = 1;
        return C_WAIT;
    }
    return wait_input(out);
}

static int c_pinch(SB *out) {
    if (P.phase == 0) {
        double amount, x, y;
        if (!parse_double(arg(1), &amount)) return fail(out, "usage: pinch <amount> [x y]   (0.1 zooms in 10%, -0.1 out)");
        // like a trackpad, the pinch happens where the pointer is (or at x y, or the view center)
        Rectangle m = main_center_rect();
        P.target = inp_mouse();
        if (!CheckCollisionPointRec(P.target, m)) P.target = (Vector2){ m.x + m.width / 2, m.y + m.height / 2 };
        if (P.argc == 4 && parse_double(arg(2), &x) && parse_double(arg(3), &y)) P.target = (Vector2){ (float)x, (float)y };
        inp_inject_magnify(P.target, (float)amount);
        P.phase = 1;
        return C_WAIT;
    }
    return wait_input(out);
}

static int c_key(SB *out) {
    if (P.phase == 0) {
        int key = has_arg(1) ? inp_key_from_name(arg(1)) : 0;
        if (!key) return fail(out, "usage: key <name> [cmd] [shift] [alt]");
        bool cmd = false, shift = false, alt = false;
        for (int i = 2; i < P.argc; i++) {
            if (!strcasecmp(arg(i), "cmd") || !strcasecmp(arg(i), "ctrl")) cmd = true;
            else if (!strcasecmp(arg(i), "shift")) shift = true;
            else if (!strcasecmp(arg(i), "alt") || !strcasecmp(arg(i), "option")) alt = true;
            else return fail(out, "modifiers: cmd shift alt");
        }
        inp_inject_key(key, cmd, shift, alt);
        P.target = inp_mouse();
        P.phase = 1;
        return C_WAIT;
    }
    return wait_input(out);
}

static int c_type(SB *out) {
    if (P.phase == 0) {
        if (!has_arg(1)) return fail(out, "usage: type <text>");
        // a single character may be a shortcut typed as such (< and > change the video speed)
        if (!ui_text_focused() && strlen(arg(1)) != 1)
            return fail(out, "no text field is focused (click one first; single characters go to shortcuts)");
        inp_inject_text(arg(1));
        P.target = inp_mouse();
        P.phase = 1;
        return C_WAIT;
    }
    return wait_input(out);
}

static int c_view(SB *out) {
    if (!strcmp(arg(1), "library")) A.view = VIEW_LIBRARY;
    else if (!strcmp(arg(1), "new")) A.view = VIEW_NEW;
    else if (!strcmp(arg(1), "courses")) A.view = VIEW_COURSES;
    else if (!strcmp(arg(1), "settings")) A.view = VIEW_SETTINGS;
    else return fail(out, "usage: view library|new|courses");
    return C_OK;
}

static int c_sidebar(SB *out) {
    if (P.phase == 0) {
        if (!strcmp(arg(1), "show")) app_set_sidebar(true);
        else if (!strcmp(arg(1), "hide")) app_set_sidebar(false);
        else if (!strcmp(arg(1), "toggle") || !has_arg(1)) app_set_sidebar(!A.sidebar_open);
        else return fail(out, "usage: sidebar show|hide|toggle");
        P.phase = 1;
    }
    // let the slide animation finish
    if (fabsf(A.sidebar_w - (A.sidebar_open ? SIDEBAR_W : 0)) > 0.01f && !timed_out(2)) return C_WAIT;
    sb_printf(out, ",\"sidebar\":%s", A.sidebar_open ? "true" : "false");
    return C_OK;
}

static int c_window(SB *out) {
    if (P.phase == 0) {
        double w, h;
        if (!parse_double(arg(1), &w) || !parse_double(arg(2), &h)) return fail(out, "usage: window <width> <height>");
        SetWindowSize((int)w, (int)h);
        P.phase = 1;
        P.frames = 3;
    }
    if (P.frames-- > 0) return C_WAIT;
    sb_printf(out, ",\"w\":%d,\"h\":%d", GetScreenWidth(), GetScreenHeight());
    return C_OK;
}

static int c_library(SB *out) {
    if (!has_arg(1)) return fail(out, "usage: library <folder>");
    char p[PATH_LEN];
    abs_path(arg(1), p, sizeof(p));
    if (!DirectoryExists(p)) return fail(out, "not a folder");
    app_set_library(p);
    sb_printf(out, ",\"count\":%d", A.nlib);
    return C_OK;
}

static int c_refresh(SB *out) {
    app_scan_library();
    sb_printf(out, ",\"count\":%d", A.nlib);
    return C_OK;
}

static int c_open(SB *out) {
    if (!has_arg(1)) return fail(out, "usage: open <file.pdf|video|http(s) video URL> [page|time]");
    char p[PATH_LEN];
    bool url = !strncmp(arg(1), "http://", 7) || !strncmp(arg(1), "https://", 8);   // a stream (tests: slow_http.py)
    if (url) snprintf(p, sizeof(p), "%s", arg(1));
    else abs_path(arg(1), p, sizeof(p));
    if (!url && !FileExists(p)) return fail(out, "file not found");
    int page = -1;
    double seconds = -1;
    if (has_arg(2)) {
        if (is_video_file(p)) seconds = parse_time(arg(2));
        else page = atoi(arg(2)) - 1;
    }
    if (!app_open(p, page, seconds, true)) return fail(out, A.toast);
    sb_puts(out, ",\"tab\":");
    tab_json(out, A.active);
    return C_OK;
}

static int c_tab(SB *out) {
    if (!has_arg(1)) return fail(out, "usage: tab <index|title>");
    int idx = atoi(arg(1)) - 1;
    if (idx < 0) {
        for (int i = 0; i < A.ntabs; i++) if (strcasestr(app_tab_title(&A.tabs[i]), arg(1))) { idx = i; break; }
        for (int k = 0; idx < 0 && k < A.nspaces; k++) {   // or in another group
            for (int i = 0; k != A.space && idx < 0 && i < A.spaces[k].ntabs; i++) if (strcasestr(app_tab_title(&A.spaces[k].tabs[i]), arg(1))) idx = i;
            if (idx >= 0) app_enter_space(k);
        }
    }
    if (idx < 0 || idx >= A.ntabs) return fail(out, "no such tab");
    app_set_active(idx);   // as a click on the tab: the place left goes on the history
    sb_puts(out, ",\"tab\":");
    tab_json(out, idx);
    return C_OK;
}

static int c_close(SB *out) {
    if (!A.ntabs) return fail(out, "no tabs open");
    int idx = has_arg(1) ? atoi(arg(1)) - 1 : A.active;
    if (idx < 0 || idx >= A.ntabs) return fail(out, "no such tab");
    app_close_tab(idx);
    sb_printf(out, ",\"tabs\":%d", A.ntabs);
    return C_OK;
}

static int c_back(SB *out) {
    if (!A.nhist) return fail(out, "history is empty");
    app_go_back();
    if (A.ntabs) {
        sb_puts(out, ",\"tab\":");
        tab_json(out, A.active);
    }
    return C_OK;
}

static PdfDoc *active_pdf(void) {
    Tab *t = app_active_tab();
    return t && t->kind == TAB_PDF ? t->pdf : NULL;
}

static Video *active_video(void) {
    Tab *t = app_active_tab();
    return t && t->kind == TAB_VIDEO ? t->video : NULL;
}

// find <text>: the find bar searches the active PDF for it; the reply comes once every page is searched
static int c_find(SB *out) {
    PdfDoc *d = active_pdf();
    if (!d) return fail(out, "the active tab is not a PDF");
    if (P.phase == 0) {
        if (!has_arg(1)) return fail(out, "usage: find <text>");
        snprintf(A.find_q, sizeof(A.find_q), "%s", arg(1));
        A.find_open = true;
        P.phase = 1;
        P.frames = 600;
    }
    int cur, count;
    bool done;
    pdf_find_status(d, &cur, &count, &done);
    if (!done && P.frames-- > 0) return C_WAIT;
    if (P.frames-- > 590) return C_WAIT;   // a few frames more: the scroll to the match settles
    sb_printf(out, ",\"count\":%d,\"current\":%d,\"page\":%d", count, cur, pdf_current_page(d) + 1);
    return C_OK;
}

// find-next [-1]: the next (or previous) match
static int c_find_next(SB *out) {
    PdfDoc *d = active_pdf();
    if (!d) return fail(out, "the active tab is not a PDF");
    if (P.phase == 0) {
        pdf_find_step(d, has_arg(1) && atoi(arg(1)) < 0 ? -1 : 1);
        P.phase = 1;
        P.frames = 20;   // the scroll eases
    }
    if (P.frames-- > 0) return C_WAIT;
    int cur, count;
    bool done;
    pdf_find_status(d, &cur, &count, &done);
    sb_printf(out, ",\"current\":%d,\"page\":%d", cur, pdf_current_page(d) + 1);
    return C_OK;
}

static int c_page(SB *out) {
    PdfDoc *d = active_pdf();
    if (!d) return fail(out, "the active tab is not a PDF");
    if (P.phase == 0) {
        int n = atoi(arg(1));
        if (n < 1 || n > pdf_page_count(d)) return fail(out, "usage: page <1..pages>");
        pdf_goto_page(d, n - 1);
        P.phase = 1;
        P.frames = 2;
    }
    if (P.frames-- > 0) return C_WAIT;
    sb_printf(out, ",\"page\":%d", pdf_current_page(d) + 1);
    return C_OK;
}

static int c_zoom(SB *out) {
    PdfDoc *d = active_pdf();
    if (!d) return fail(out, "the active tab is not a PDF");
    double z;
    if (!strcmp(arg(1), "fit")) pdf_fit_width(d);
    else if (!strcmp(arg(1), "in")) pdf_zoom_by(d, 1.15f);
    else if (!strcmp(arg(1), "out")) pdf_zoom_by(d, 1 / 1.15f);
    else if (parse_double(arg(1), &z) && z > 0) pdf_set_zoom(d, z > 10 ? (float)(z / 100) : (float)z);   // 1.5 or 150
    else return fail(out, "usage: zoom <factor|percent|fit|in|out>");
    sb_puts(out, ",\"zoom\":");
    sb_json_num(out, pdf_zoom(d));
    return C_OK;
}

// Same text as the link's tooltip: "Go to page 3", "Open slide 2 of deck.pdf", "Play recording from 12:34"
static void link_description(PdfDoc *d, const PdfLinkInfo *l, char *out, int len) {
    if (l->target_page >= 0) snprintf(out, len, "Go to page %d", l->target_page + 1);
    else app_describe_link(l->uri, pdf_path(d), out, len);
}

static int c_links(SB *out) {
    PdfDoc *d = active_pdf();
    if (!d) return fail(out, "the active tab is not a PDF");
    PdfLinkInfo links[256];
    int n = pdf_visible_links(d, links, 256);
    sb_puts(out, ",\"links\":[");
    for (int i = 0; i < n; i++) {
        char desc[1024];
        link_description(d, &links[i], desc, sizeof(desc));
        sb_printf(out, "%s{\"index\":%d,\"page\":%d,\"uri\":", i ? "," : "", i + 1, links[i].page + 1);
        sb_json_str(out, links[i].uri);
        sb_puts(out, ",\"description\":");
        sb_json_str(out, desc);
        sb_printf(out, ",\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d}", (int)links[i].rect.x, (int)links[i].rect.y,
                  (int)links[i].rect.width, (int)links[i].rect.height);
    }
    sb_puts(out, "]");
    return C_OK;
}

// Clicks a visible link, or drags across it from its left edge to its right one (selecting its text)
static int link_action(SB *out, bool drag) {
    if (P.phase == 0) {
        PdfDoc *d = active_pdf();
        if (!d) return fail(out, "the active tab is not a PDF");
        PdfLinkInfo links[256];
        int n = pdf_visible_links(d, links, 256), idx = -1;
        int k = atoi(arg(1));
        if (k >= 1 && k <= n) idx = k - 1;
        else if (has_arg(1)) {   // match by uri or description text
            for (int i = 0; i < n && idx < 0; i++) {
                char desc[1024];
                link_description(d, &links[i], desc, sizeof(desc));
                if (strcasestr(links[i].uri, arg(1)) || strcasestr(desc, arg(1))) idx = i;
            }
        }
        if (idx < 0) return fail(out, "usage: link <index|text>  (see `links`)");
        Rectangle r = links[idx].rect;
        Rectangle m = A.main_rect;
        // click the visible part of the link
        float x0 = fmaxf(r.x, m.x), x1 = fminf(r.x + r.width, m.x + m.width);
        float y0 = fmaxf(r.y, m.y), y1 = fminf(r.y + r.height, m.y + m.height);
        P.target = (Vector2){ (x0 + x1) / 2, (y0 + y1) / 2 };
        if (drag) {
            P.target.x = x1 - 1;
            inp_inject_drag((Vector2){ x0 + 1, P.target.y }, P.target, 12);
        } else {
            inp_inject_click(P.target, MOUSE_BUTTON_LEFT);
        }
        P.phase = 1;
        return C_WAIT;
    }
    return wait_input(out);
}

static int c_link(SB *out) { return link_action(out, false); }
static int c_drag_link(SB *out) { return link_action(out, true); }

static int c_play(SB *out) {
    Video *v = active_video();
    if (!v) return fail(out, "the active tab is not a video");
    video_play(v);
    return C_OK;
}

static int c_pause(SB *out) {
    Video *v = active_video();
    if (!v) return fail(out, "the active tab is not a video");
    video_pause(v);
    return C_OK;
}

static int c_seek(SB *out) {
    Video *v = active_video();
    if (!v) return fail(out, "the active tab is not a video");
    if (P.phase == 0) {
        if (!has_arg(1)) return fail(out, "usage: seek <seconds|MM:SS|+N|-N>");
        const char *a = arg(1);
        double t = parse_time(a[0] == '+' || a[0] == '-' ? a + 1 : a);
        if (a[0] == '+') t = video_time(v) + t;
        else if (a[0] == '-') t = video_time(v) - t;
        video_seek(v, t);
        P.phase = 1;
    }
    if (video_seeking(v) && !timed_out(10)) return C_WAIT;
    sb_puts(out, ",\"time\":");
    sb_json_num(out, video_time(v));
    return C_OK;
}

static int c_volume(SB *out) {
    Video *v = active_video();
    double vol;
    if (!v) return fail(out, "the active tab is not a video");
    if (!parse_double(arg(1), &vol)) return fail(out, "usage: volume <0..1>");
    video_set_volume(v, (float)vol);
    return C_OK;
}

static int c_speed(SB *out) {
    Video *v = active_video();
    double speed;
    if (!v) return fail(out, "the active tab is not a video");
    if (!parse_double(arg(1), &speed) || speed < 0.5 || speed > 4) return fail(out, "usage: speed <0.5..4>");
    app_set_video_speed(v, speed);
    sb_puts(out, ",\"speed\":");
    sb_json_num(out, video_speed(v));
    return C_OK;
}

static int c_set(SB *out) {
    if (P.argc != 3) return fail(out, "usage: set course|slides|output|electra|document <value>");
    const char *f = arg(1), *v = arg(2);
    if (!strcmp(f, "course")) snprintf(A.course, sizeof(A.course), "%s", v);
    else if (!strcmp(f, "slides")) snprintf(A.slides, sizeof(A.slides), "%s", v);
    else if (!strcmp(f, "output")) snprintf(A.output, sizeof(A.output), "%s", v);
    else if (!strcmp(f, "electra")) {
        // electra runs from the output folder, so a relative path to a script must be made absolute
        if (strchr(v, '/') && v[0] != '/') abs_path(v, A.electra, sizeof(A.electra));
        else snprintf(A.electra, sizeof(A.electra), "%s", v);
    }
    else if (!strcmp(f, "document")) snprintf(A.doc_name, sizeof(A.doc_name), "%s", v);
    else return fail(out, "fields: course slides output electra document");
    return C_OK;
}

static int c_option(SB *out) {
    bool *opt = NULL;
    const char *n = arg(1);
    if (!strcmp(n, "force")) opt = &A.opt_force;
    else if (!strcmp(n, "force-latex")) opt = &A.opt_force_latex;
    else if (!strcmp(n, "skip-latex")) opt = &A.opt_skip_latex;
    else if (!strcmp(n, "sequential")) opt = &A.opt_sequential;
    else if (!strcmp(n, "denoise")) opt = &A.opt_denoise;
    else if (!strcmp(n, "document")) opt = &A.opt_document;
    if (!opt || (strcmp(arg(2), "on") && strcmp(arg(2), "off"))) return fail(out, "usage: option force|force-latex|skip-latex|sequential|denoise|document on|off");
    *opt = !strcmp(arg(2), "on");
    return C_OK;
}

static int c_add_video(SB *out) {
    if (!has_arg(1)) return fail(out, "usage: add-video <path>");
    for (int i = 1; i < P.argc; i++) {
        char p[PATH_LEN];
        abs_path(arg(i), p, sizeof(p));
        if (!FileExists(p)) return fail(out, "file not found");
        app_add_video(p);
    }
    sb_printf(out, ",\"videos\":%d", A.nvideos);
    return C_OK;
}

static int c_clear_videos(SB *out) {
    if (A.run.running) return fail(out, "a transcription is running");
    A.nvideos = 0;
    return C_OK;
}

static int c_start(SB *out) {
    if (!app_start_job()) return fail(out, A.form_error);
    return C_OK;
}

static int c_cancel(SB *out) {
    if (!A.run.running) return fail(out, "no transcription is running");
    runner_cancel(&A.run);
    return C_OK;
}

static int c_wait_job(SB *out) {
    if (A.run.running && !timed_out(timeout_arg(1, 3600))) return C_WAIT;
    if (A.run.running) return fail(out, "timeout");
    sb_puts(out, ",\"job\":");
    job_json(out);
    return C_OK;
}

static int c_log(SB *out) {
    int n = has_arg(1) ? atoi(arg(1)) : 20, total = runner_line_count(&A.run);
    sb_puts(out, ",\"lines\":[");
    for (int i = total - n < 0 ? 0 : total - n, k = 0; i < total; i++, k++) {
        if (k) sb_puts(out, ",");
        sb_json_str(out, runner_line(&A.run, i));
    }
    sb_puts(out, "]");
    return C_OK;
}

static int c_wait(SB *out) {
    double ms;
    if (!parse_double(arg(1), &ms)) return fail(out, "usage: wait <milliseconds>");
    return timed_out(ms / 1000.0) ? C_OK : C_WAIT;
}

static int c_frames(SB *out) {
    if (P.phase == 0) {
        P.frames = has_arg(1) ? atoi(arg(1)) : 1;
        P.phase = 1;
    }
    return P.frames-- > 0 ? C_WAIT : C_OK;
}

static bool app_busy(void) {
    if (!inp_queue_empty() || plat_dialog_busy()) return true;
    for (int i = 0; i < A.ntabs; i++) {
        Tab *t = &A.tabs[i];
        if ((i == A.active || t->beside) && t->kind == TAB_PDF && pdf_busy(t->pdf)) return true;
        if (t->kind == TAB_VIDEO && video_seeking(t->video)) return true;
    }
    return fabsf(A.sidebar_w - (A.sidebar_open ? SIDEBAR_W : 0)) > 0.01f;
}

static int c_idle(SB *out) {
    // idle for two consecutive frames: pages rasterized, seeks done, animations settled
    if (P.phase == 0) {
        P.phase = 1;
        P.frames = 0;
    }
    P.frames = app_busy() ? 0 : P.frames + 1;
    if (P.frames >= 2) {
        sb_printf(out, ",\"ms\":%.0f", (GetTime() - P.t0) * 1000);
        return C_OK;
    }
    if (timed_out(timeout_arg(1, 10))) return fail(out, "timeout");
    return C_WAIT;
}

static int c_wait_for(SB *out) {
    if (!has_arg(1)) return fail(out, "usage: wait-for <label> [timeout]");
    const UIWidget *w = find_widget(arg(1), NULL);
    if (w) {
        sb_puts(out, ",\"widget\":");
        widget_json(out, w);
        return C_OK;
    }
    if (timed_out(timeout_arg(2, 10))) return fail(out, "timeout");
    return C_WAIT;
}

static int c_wait_until(SB *out) {
    if (P.argc != 4 && P.argc != 5) return fail(out, "usage: wait-until <key> <op> <value> [timeout_s]");
    char v[PATH_LEN];
    if (!state_value(arg(1), v, sizeof(v))) return fail(out, "unknown key");
    bool valid;
    bool ok = script_compare(v, arg(2), arg(3), &valid);
    if (!valid) return fail(out, "invalid operator");
    if (ok) {
        sb_puts(out, ",\"value\":");
        sb_json_str(out, v);
        return C_OK;
    }
    if (!timed_out(timeout_arg(4, 10))) return C_WAIT;
    failures++;
    sb_clear(out);
    sb_printf(out, "timed out waiting for %s %s %s, got '%s'", arg(1), arg(2), arg(3), v);
    return C_ERR;
}

static int c_screenshot(SB *out) {
    if (P.phase == 0) {
        if (!has_arg(1)) return fail(out, "usage: screenshot <file.png>");
        abs_path(arg(1), P.shot_path, sizeof(P.shot_path));
        P.shot_req = true;
        P.shot_done = false;
        P.phase = 1;
        return C_WAIT;
    }
    if (!P.shot_done) return C_WAIT;
    if (!P.shot_w) return fail(out, "could not write the screenshot");
    sb_puts(out, ",\"path\":");
    sb_json_str(out, P.shot_path);
    sb_printf(out, ",\"width\":%d,\"height\":%d", P.shot_w, P.shot_h);
    return C_OK;
}

static int c_echo(SB *out) {
    sb_puts(out, ",\"text\":");
    SB text;
    sb_init(&text);
    for (int i = 1; i < P.argc; i++) {
        if (i > 1) sb_puts(&text, " ");
        sb_puts(&text, arg(i));
    }
    sb_json_str(out, text.buf ? text.buf : "");
    sb_free(&text);
    return C_OK;
}

static int c_quit(SB *out) {
    quit_req = true;
    exit_code = has_arg(1) ? atoi(arg(1)) : (failures ? 1 : 0);
    sb_printf(out, ",\"exit\":%d,\"failures\":%d", exit_code, failures);
    return C_OK;
}

static const struct {
    const char *name;
    CmdFn fn;
    const char *usage;
} CMDS[] = {   // (commands listed in SETTLE reply only once the new UI has been drawn)
    { "help", c_help, "help" },
    { "state", c_state, "state                      full app state as JSON" },
    { "get", c_get, "get <key>                  one value, e.g. active.page, job.state" },
    { "expect", c_expect, "expect <key> <op> <value>  assertion (== != < <= > >= ~); failures make --script exit 1" },
    { "widgets", c_widgets, "widgets [filter]           interactive widgets of the last frame" },
    { "click", c_click, "click <label> | <x> <y>    click a widget (\"kind:label\" narrows) or a point" },
    { "dblclick", c_dblclick, "dblclick <label> | <x> <y> double click" },
    { "press", c_press, "press <label> | <x> <y>    left button down and held (until release)" },
    { "release", c_release, "release                    left button up where the pointer is" },
    { "move", c_move, "move <label> | <x> <y>     hover (tooltips appear)" },
    { "drag", c_drag, "drag <x1> <y1> <x2> <y2>" },
    { "scroll", c_scroll, "scroll [notches] [x y]     mouse wheel (40 pt per notch), negative scrolls down" },
    { "pinch", c_pinch, "pinch <amount> [x y]       trackpad pinch at the pointer (or x y): 0.1 zooms in 10%" },
    { "key", c_key, "key <name> [cmd] [shift] [alt]" },
    { "type", c_type, "type <text>                into the focused field (one character: as a shortcut)" },
    { "view", c_view, "view library|new|courses|settings" },
    { "sidebar", c_sidebar, "sidebar show|hide|toggle" },
    { "window", c_window, "window <width> <height>" },
    { "library", c_library, "library <folder>" },
    { "refresh", c_refresh, "refresh                    rescan the library folder" },
    { "open", c_open, "open <pdf|video> [page|time]" },
    { "tab", c_tab, "tab <index|title>" },
    { "close", c_close, "close [index]" },
    { "back", c_back, "back" },
    { "page", c_page, "page <n>" },
    { "find", c_find, "find <text>   (the find bar of the active PDF; replies when it has searched every page)" },
    { "find-next", c_find_next, "find-next [-1]   (the next match, or the previous one)" },
    { "zoom", c_zoom, "zoom <factor|percent|fit|in|out>" },
    { "links", c_links, "links                      links visible in the active PDF" },
    { "link", c_link, "link <index|text>          click a visible link" },
    { "drag-link", c_drag_link, "drag-link <index|text>     drag across a visible link (selects its text)" },
    { "play", c_play, "play" },
    { "pause", c_pause, "pause" },
    { "seek", c_seek, "seek <seconds|MM:SS|+N|-N>" },
    { "volume", c_volume, "volume <0..1>" },
    { "speed", c_speed, "speed <0.5..4>   playback rate of the active video (pitch is kept)" },
    { "set", c_set, "set course|slides|output|electra <value>" },
    { "option", c_option, "option force|force-latex|skip-latex|sequential on|off" },
    { "add-video", c_add_video, "add-video <path>..." },
    { "clear-videos", c_clear_videos, "clear-videos" },
    { "start", c_start, "start                      start electra with the form values" },
    { "cancel", c_cancel, "cancel" },
    { "wait-job", c_wait_job, "wait-job [timeout_s]" },
    { "log", c_log, "log [n]                    last n lines of electra output" },
    { "wait", c_wait, "wait <ms>" },
    { "frames", c_frames, "frames [n]" },
    { "idle", c_idle, "idle [timeout_s]           until pages are rendered and seeks/animations finish" },
    { "wait-for", c_wait_for, "wait-for <label> [timeout_s]" },
    { "wait-until", c_wait_until, "wait-until <key> <op> <value> [timeout_s]   like expect, waiting until it holds" },
    { "screenshot", c_screenshot, "screenshot <file.png>" },
    { "echo", c_echo, "echo <text>" },
    { "quit", c_quit, "quit [exit_code]" },
};

static const char *SETTLE[] = { "view", "library", "refresh", "open", "tab", "close", "back", "zoom", "set",
                                "option", "add-video", "clear-videos", "start", "cancel", "play", "pause", "volume", "speed", NULL };

static int c_help(SB *out) {
    sb_puts(out, ",\"commands\":[");
    for (size_t i = 0; i < sizeof(CMDS) / sizeof(CMDS[0]); i++) {
        if (i) sb_puts(out, ",");
        sb_json_str(out, CMDS[i].usage);
    }
    sb_puts(out, "]");
    return C_OK;
}

/* ================================================================ driver */

static void reply(int status, SB *body) {
    SB line;
    sb_init(&line);
    sb_printf(&line, "{\"ok\":%s,\"cmd\":", status == C_OK ? "true" : "false");
    sb_json_str(&line, P.name);
    if (status == C_OK) {
        sb_puts(&line, body->buf ? body->buf : "");
    } else {
        sb_puts(&line, ",\"error\":");
        sb_json_str(&line, body->buf ? body->buf : "failed");
    }
    sb_puts(&line, "}");
    control_reply(P.client, line.buf);
    sb_free(&line);
}

void cmd_frame_begin(void) {
    if (!P.active) {
        char line[8192];
        int client;
        if (!control_next(line, sizeof(line), &client)) {
            if (!quit_req && control_scripts_finished()) {   // --script: quit after the last command
                quit_req = true;
                exit_code = failures ? 1 : 0;
            }
            return;
        }
        memset(&P, 0, sizeof(P));
        P.client = client;
        P.argc = script_split(line, P.argv, 64, P.store, sizeof(P.store));
        P.name = P.argc > 0 ? P.argv[0] : "";
        SB body;
        sb_init(&body);
        if (P.argc < 0) {
            P.name = "?";
            sb_puts(&body, "unterminated quote");
            reply(C_ERR, &body);
        } else if (P.argc > 0) {
            for (size_t i = 0; i < sizeof(CMDS) / sizeof(CMDS[0]); i++) {
                if (!strcmp(CMDS[i].name, P.name)) P.fn = CMDS[i].fn;
            }
            if (!P.fn) {
                sb_puts(&body, "unknown command (try `help`)");
                reply(C_ERR, &body);
            } else {
                P.active = true;
                P.t0 = GetTime();
            }
        }
        sb_free(&body);
        if (!P.active) return;
    }

    if (P.settle > 0) {   // command done; let the UI catch up before replying
        if (--P.settle == 0) {
            reply(C_OK, &P.result);
            sb_free(&P.result);
            P.active = false;
        }
        return;
    }
    SB body;
    sb_init(&body);
    int r = P.fn(&body);
    bool settle = false;
    for (int i = 0; r == C_OK && SETTLE[i]; i++) settle |= !strcmp(SETTLE[i], P.name);
    if (settle) {
        P.result = body;
        P.settle = 2;
        return;
    }
    if (r != C_WAIT) {
        reply(r, &body);
        P.active = false;
    }
    sb_free(&body);
}

bool cmd_frame_end(void) {
    if (P.shot_req) {
        P.shot_req = false;
        rlDrawRenderBatchActive();   // the last draws are still batched; flush them into the framebuffer
        Image img = LoadImageFromScreen();
        P.shot_w = ExportImage(img, P.shot_path) ? img.width : 0;
        P.shot_h = img.height;
        UnloadImage(img);
        P.shot_done = true;
    }
    return quit_req;
}

int cmd_exit_code(void) { return exit_code; }
