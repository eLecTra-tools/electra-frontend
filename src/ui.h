// ui.h - Minimal immediate-mode widget kit on top of raylib (theme, fonts, widgets, icons)
#ifndef ELECTRA_UI_H
#define ELECTRA_UI_H

#include "raylib.h"
#include <stdbool.h>

typedef struct {
    Color bg, sidebar, panel, surface, surface_hi, border;
    Color text, muted, faint;
    Color accent, accent_hi, accent_soft;
    Color teal, success, danger, warn;
    Color page_bg;
} Theme;

// A font atlas rasterized at size*dpi, drawn at its logical size
typedef struct {
    Font font;
    float size;
} UIFont;

typedef struct {
    UIFont ui, bold, small, title, mono, tiny;   // tiny: 10 pt bold, for labels inside icons
} Fonts;

extern Theme T;
extern Fonts F;

enum { BTN_PRIMARY, BTN_SECONDARY, BTN_GHOST, BTN_DANGER };

enum {
    ICON_NONE, ICON_FOLDER, ICON_PLUS, ICON_X, ICON_CHECK, ICON_PLAY, ICON_BACK,
    ICON_ZOOM_IN, ICON_ZOOM_OUT, ICON_FIT, ICON_REFRESH, ICON_DOC, ICON_LIBRARY,
    ICON_SPARK, ICON_STOP, ICON_EXTERNAL, ICON_SLIDES, ICON_COPY, ICON_SIDEBAR, ICON_PAUSE, ICON_VIDEO,
    ICON_REWIND, ICON_FORWARD,  // open circular arrows ("10" goes inside, drawn as text)
    ICON_COURSES, ICON_CHEVRON, ICON_DOWNLOAD, ICON_GEAR, ICON_TRASH, ICON_SEARCH, ICON_UP, ICON_DOWN, ICON_SPLIT, ICON_LIST
};

// Every interactive widget drawn in a frame is recorded so scripts can find and click it
typedef struct {
    char kind[12];           // button, icon, checkbox, field, item
    char label[192];
    char value[192];         // field text / checkbox state
    Rectangle rect;
    bool enabled;
} UIWidget;

void ui_load_fonts(float dpi);
void ui_unload_fonts(void);

void ui_begin_frame(void);
void ui_end_frame(void);

bool ui_hover(Rectangle r);
void ui_clip(Rectangle r);   // until ui_unclip, drawing and the pointer stay in r (a scrolled list)
void ui_unclip(void);
// press+release inside r; a non-NULL name registers the area as an "item" widget
bool ui_clicked(Rectangle r, const char *name);
void ui_set_cursor(int cursor);
void ui_tooltip(const char *text);
bool ui_text_focused(void);
void ui_clear_focus(void);
void ui_focus_field(char *buf, const char *label);   // gives the text field editing buf the keyboard
const char *ui_focused_label(void);
const char *ui_tooltip_text(void);   // tooltip shown in the last frame, or ""

int ui_widget_count(void);           // widgets of the last completed frame
const UIWidget *ui_widget(int i);
void ui_register(const char *kind, const char *label, const char *value, Rectangle r, bool enabled);

Vector2 ui_measure(UIFont f, const char *s);
void ui_text(UIFont f, const char *s, float x, float y, Color c);
// Draws s inside r, vertically centered; align: 0 left, 1 center, 2 right. Truncates with an ellipsis.
void ui_text_in(UIFont f, const char *s, Rectangle r, int align, Color c);
// Copies s into out, truncated with "..." so that it fits in max_w
void ui_ellipsize(UIFont f, const char *s, float max_w, char *out, int outlen);

bool ui_button(Rectangle r, const char *label, int style, int icon);
bool ui_icon_button(Rectangle r, int icon, const char *tooltip, bool enabled);
bool ui_checkbox(Rectangle r, const char *label, bool *value);
bool ui_textfield(Rectangle r, char *buf, int cap, const char *placeholder);

void ui_icon(int icon, Rectangle r, Color c);
void ui_spinner(Vector2 center, float radius, Color c);
void ui_panel(Rectangle r, Color fill, bool border);
// Anti-aliased shapes (the window has no MSAA). Radii and thickness in points; `roundness` as
// raylib's DrawRectangleRounded (fraction of the shorter side). Outlines surround the rectangle,
// ring strokes lie inside the radius.
void ui_rrect(Rectangle r, float radius, Color c);
void ui_rrect_lines(Rectangle r, float radius, float thick, Color c);
void ui_rounded(Rectangle r, float roundness, Color c);
void ui_rounded_lines(Rectangle r, float roundness, float thick, Color c);
void ui_circle(Vector2 center, float radius, Color c);
void ui_ring(Vector2 center, float radius, float thick, Color c);
void ui_unload_shapes(void);
Image ui_app_icon(int size);   // the sidebar logo as an app icon (size x size RGBA, free with UnloadImage)

#endif
