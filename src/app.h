// app.h - Application state and operations shared by the UI (main.c) and scripting (commands.c)
#ifndef ELECTRA_APP_H
#define ELECTRA_APP_H

#include "pdfview.h"
#include "runner.h"
#include "video.h"

#include <stdbool.h>

#define PATH_LEN 2048
#define MAX_TABS 16
#define MAX_LIB 512
#define MAX_HIST 64
#define SIDEBAR_W 248.0f

enum { VIEW_LIBRARY, VIEW_NEW, VIEW_COURSES, VIEW_SETTINGS };
enum { TAB_PDF, TAB_VIDEO, TAB_LOADING, TAB_COURSE };

typedef struct { char path[PATH_LEN]; char name[512]; } LibEntry;
typedef struct { char path[PATH_LEN]; float scroll; double time; } HistEntry;
// A recording being opened (Webex is asked for a link, then the stream connects): its tab shows a
// loader, becomes the video's tab once it plays, or says why it could not open
typedef struct {
    char key[160];           // the opening (CO.opening)
    char title[256];
    char path[PATH_LEN];     // its Webex page, "" until known
    char error[512];
    bool failed;
    // reopened with the last session: opened when its tab is shown, then left paused where it was
    bool resume, paused;
    double resume_at;        // seconds, -1: from the position remembered for it
    Rectangle zoom;          // the zoomed region the video gets
    bool zoom_on;
} Pending;
// A course's page (its recordings and materials) in a tab of its own
typedef struct {
    int id;                  // the WeBeep course id
    char path[32];           // "course:<id>": what tabs and the history know it by
    char name[256];
    bool quiet;              // reopened with the last session: read again without opening the sign-in window
} CourseTab;
typedef struct {
    int kind;
    PdfDoc *pdf;
    Video *video;
    Pending *pending;
    CourseTab *course;
    // (experimental) a video's zoomed region, shown beside it: 0..1 of the frame's width and height
    Rectangle zoom;
    bool zoom_on;            // shown
    bool zoom_pick;          // the user is dragging a new one over the picture
    // the tab bar: dragging a tab moves it
    bool held;               // the button went down on it...
    bool dragged;            // ...and moved: it follows the pointer
    float grab;              // where in the tab the pointer took it
    float slide;             // how far it is drawn from its place, easing to 0
    // a stream that broke (its link expired, the network changed) and gets a new link
    int retries;             // since it broke
    double retry_at;         // when the next one is due
    bool retry_asked;        // the last one could open the sign-in window
    bool sign_in_declined;   // the user closed that window: only the tab's button opens it again
} Tab;

typedef struct {
    int view;
    float dpi;
    bool sidebar_open;
    float sidebar_w;         // animated towards SIDEBAR_W or 0
    Rectangle main_rect;     // content area of the last frame

    char library[PATH_LEN];
    LibEntry lib[MAX_LIB];
    int nlib;
    float lib_scroll;

    Tab tabs[MAX_TABS];
    int ntabs, active;
    HistEntry hist[MAX_HIST];
    int nhist;
    bool back_opening;       // Back is reopening a closed recording: its loading tab is not a new place

    char course[256], slides[PATH_LEN], output[PATH_LEN], electra[1024];
    char videos[RUN_MAX_VIDEOS][PATH_LEN];
    int nvideos;
    bool opt_force, opt_force_latex, opt_skip_latex, opt_sequential, opt_denoise;
    char form_error[256];
    Rectangle slides_rect, output_rect;
    float videos_scroll, cards_scroll, log_scroll;
    bool log_follow;

    Runner run;
    bool was_running;

    // video player chrome
    double last_activity;
    bool scrubbing;
    bool speed_menu;         // playback speed menu open
    double video_speed;      // last chosen playback speed; videos open at it
    bool voice_menu;         // voice filters menu open
    int voice;               // VOICE_* filters, of every video
    Rectangle last_zoom;     // (experimental) the region last zoomed, offered for the next video
    bool zoom_enhance;       // (experimental) the zoomed region with stretched contrast and sharpened
    bool find_open;          // the find bar of the document toolbar (Cmd+F)
    bool find_focus;         // give its field the keyboard on the next frame
    char find_q[256];        // what it searches the active PDF for
    float zoom_split;        // (experimental) the share of the width the video takes beside a zoomed region
    double scrub_time;

    char popup_title[128];   // a message that stays until it is dismissed ("" none), over everything
    char popup[1024];
    char toast[512];
    double toast_until;
    bool toast_error;
    float frame_ms[120];     // recent frame times, for `state`
    int frame_i;
    char llm[64];
    char window_title[600];
} App;

extern App A;

void toast(bool error, const char *fmt, const char *arg);
void app_popup(const char *title, const char *text);   // text: lines split at '\n'

Tab *app_active_tab(void);
const char *app_tab_title(const Tab *t);
void app_copy_text(const char *text);   // to the clipboard (kept inside the app in --script runs)
const char *app_copied_text(void);      // what was copied last
const char *app_tab_path(const Tab *t);

void app_set_library(const char *path);
void app_scan_library(void);
void app_save_settings(void);
void app_config_file(char *out, int outlen, const char *name);   // a file in the config folder
void app_command_preview(char *out, size_t outlen);   // the electra command the form would run
void app_set_voice(int filters);   // VOICE_* (vdec.h), for every video from now on
void app_set_video_speed(Video *v, double speed);   // also the speed new videos open at
bool app_open(const char *path, int page, double seconds, bool remember);   // PDF or video
void app_close_tab(int i);
void app_set_active(int i);   // the tab in front (the place left goes on the history)
void app_go_back(void);
void app_follow_link(const char *uri, const char *doc_path);
void app_describe_link(const char *uri, const char *doc_path, char *out, int outlen);
void app_add_video(const char *path);
// The form is for this course: another one starts it anew (no videos or slides, its own Notes folder)
void app_form_course(const char *course);
bool app_start_job(void);
void app_set_sidebar(bool open);
void app_close_find(void);
void app_open_course(int i);   // course i of the list (CO.courses) in its tab, opened or brought to the front   // the find bar of the document toolbar

// courses_view.c
void draw_courses_view(Rectangle r);   // the course list
void draw_course_tab(Rectangle r, const CourseTab *c);   // a course's page in its tab
void draw_settings_view(Rectangle r);
void app_config_path(char *out, int outlen);   // the settings file shared with electra
void app_config_changed(void);                 // after CFG was saved
void courses_view_entered(void);   // the view was switched to

// commands.c: scripting entry points, called from the main loop
void cmd_frame_begin(void);
bool cmd_frame_end(void);   // before EndDrawing; returns true when the app should quit
int cmd_exit_code(void);

#endif
