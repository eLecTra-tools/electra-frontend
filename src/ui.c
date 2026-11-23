// ui.c - Minimal immediate-mode widget kit on top of raylib
#include "ui.h"
#include "input.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RGB(h) ((Color){ (unsigned char)(((h) >> 16) & 0xFF), (unsigned char)(((h) >> 8) & 0xFF), (unsigned char)((h) & 0xFF), 255 })

Theme T = {
    .bg          = RGB(0x15161A),
    .sidebar     = RGB(0x1B1C21),
    .panel       = RGB(0x1F2026),
    .surface     = RGB(0x272930),
    .surface_hi  = RGB(0x30333B),
    .border      = RGB(0x33363F),
    .text        = RGB(0xE7E9EE),
    .muted       = RGB(0x9BA1AC),
    .faint       = RGB(0x5F6570),
    .accent      = RGB(0x6E8BFF),
    .accent_hi   = RGB(0x8AA1FF),
    .accent_soft = { 0x6E, 0x8B, 0xFF, 0x33 },
    .teal        = RGB(0x2DD4BF),
    .success     = RGB(0x34D399),
    .danger      = RGB(0xF87171),
    .warn        = RGB(0xFBBF24),
    .page_bg     = RGB(0x101114),
};

Fonts F;

static struct {
    unsigned active;        // widget currently pressed
    unsigned focus;         // focused text field
    int cursor, last_cursor;
    char tooltip[512], last_tooltip[512];
    float tooltip_time;
    float dpi;
    char focus_label[192];
} U = { .last_cursor = -1, .dpi = 1.0f };

#define MAX_WIDGETS 1024
static UIWidget widgets[2][MAX_WIDGETS];
static int nwidgets[2], wbuild;   // wbuild is filled this frame, the other one is the last frame

/* ---------------------------------------------------------------- fonts */

static const char *UI_FONTS[] = {
    "~/Library/Fonts/SF-Pro-Text-Regular.otf",
    "/Library/Fonts/SF-Pro-Text-Regular.otf",
    "/System/Library/Fonts/SFNS.ttf",
    "/System/Library/Fonts/Supplemental/Arial.ttf",
    "/usr/share/fonts/truetype/inter/Inter-Regular.ttf",
    "/usr/share/fonts/opentype/inter/Inter-Regular.otf",
    "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
    "C:/Windows/Fonts/segoeui.ttf",
    NULL
};

static const char *BOLD_FONTS[] = {
    "~/Library/Fonts/SF-Pro-Text-Semibold.otf",
    "/Library/Fonts/SF-Pro-Text-Semibold.otf",
    "~/Library/Fonts/SF-Pro-Display-Semibold.otf",
    "/Library/Fonts/SF-Pro-Display-Semibold.otf",
    "/System/Library/Fonts/Supplemental/Arial Bold.ttf",
    "/usr/share/fonts/truetype/inter/Inter-SemiBold.ttf",
    "/usr/share/fonts/opentype/inter/Inter-SemiBold.otf",
    "/usr/share/fonts/truetype/noto/NotoSans-SemiBold.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
    "C:/Windows/Fonts/seguisb.ttf",
    NULL
};

static const char *MONO_FONTS[] = {
    "~/Library/Fonts/SF-Mono-Regular.otf",
    "/Library/Fonts/SF-Mono-Regular.otf",
    "/System/Library/Fonts/SFNSMono.ttf",
    "/System/Library/Fonts/Supplemental/Courier New.ttf",
    "/usr/share/fonts/truetype/jetbrains-mono/JetBrainsMono-Regular.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
    "C:/Windows/Fonts/consola.ttf",
    NULL
};

static int *codepoints(int *count) {
    static int cps[1024];
    static int n = 0;
    if (n == 0) {
        for (int c = 32; c < 127; c++) cps[n++] = c;
        for (int c = 160; c < 384; c++) cps[n++] = c;   // Latin-1 + Latin Extended-A
        static const int extra[] = { 0x2013, 0x2014, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022,
                                     0x2026, 0x2190, 0x2192, 0x00B7, 0x2212, 0x00D7 };
        for (size_t i = 0; i < sizeof(extra) / sizeof(extra[0]); i++) cps[n++] = extra[i];
    }
    *count = n;
    return cps;
}

static void expand_home(const char *in, char *out, size_t outlen) {
    const char *home = getenv("HOME");
    if (in[0] == '~' && home) snprintf(out, outlen, "%s%s", home, in + 1);
    else snprintf(out, outlen, "%s", in);
}

static UIFont load_font(const char **candidates, float size, float dpi) {
    int n;
    int *cps = codepoints(&n);
    for (int i = 0; candidates[i]; i++) {
        char path[1024];
        expand_home(candidates[i], path, sizeof(path));
        if (!FileExists(path)) continue;
        Font f = LoadFontEx(path, (int)roundf(size * dpi), cps, n);
        if (f.texture.id != 0 && f.texture.id != GetFontDefault().texture.id && f.glyphCount > 0) {
            SetTextureFilter(f.texture, TEXTURE_FILTER_BILINEAR);
            return (UIFont){ f, size };
        }
    }
    return (UIFont){ GetFontDefault(), size };
}

static void unload_font(UIFont *f) {
    if (f->font.texture.id != GetFontDefault().texture.id) UnloadFont(f->font);
}

void ui_load_fonts(float dpi) {
    U.dpi = dpi;
    F.ui    = load_font(UI_FONTS, 14, dpi);
    F.small = load_font(UI_FONTS, 12, dpi);
    F.bold  = load_font(BOLD_FONTS, 14, dpi);
    F.title = load_font(BOLD_FONTS, 20, dpi);
    F.mono  = load_font(MONO_FONTS, 12, dpi);
}

void ui_unload_fonts(void) {
    unload_font(&F.ui);
    unload_font(&F.small);
    unload_font(&F.bold);
    unload_font(&F.title);
    unload_font(&F.mono);
}

/* ---------------------------------------------------------------- frame */

void ui_register(const char *kind, const char *label, const char *value, Rectangle r, bool enabled) {
    if (nwidgets[wbuild] >= MAX_WIDGETS) return;
    UIWidget *w = &widgets[wbuild][nwidgets[wbuild]++];
    snprintf(w->kind, sizeof(w->kind), "%s", kind);
    snprintf(w->label, sizeof(w->label), "%s", label ? label : "");
    snprintf(w->value, sizeof(w->value), "%s", value ? value : "");
    w->rect = r;
    w->enabled = enabled;
}

int ui_widget_count(void) { return nwidgets[!wbuild]; }
const UIWidget *ui_widget(int i) { return &widgets[!wbuild][i]; }
const char *ui_focused_label(void) { return U.focus ? U.focus_label : ""; }
const char *ui_tooltip_text(void) { return U.tooltip_time >= 0.35f ? U.last_tooltip : ""; }

void ui_begin_frame(void) {
    wbuild = !wbuild;
    nwidgets[wbuild] = 0;
    U.cursor = MOUSE_CURSOR_DEFAULT;
    U.tooltip[0] = '\0';
}

static void draw_tooltip(void) {
    if (U.tooltip[0] && strcmp(U.tooltip, U.last_tooltip) == 0) {
        U.tooltip_time += GetFrameTime();
    } else {
        U.tooltip_time = 0;
        snprintf(U.last_tooltip, sizeof(U.last_tooltip), "%s", U.tooltip);
    }
    if (!U.tooltip[0] || U.tooltip_time < 0.35f) return;

    Vector2 m = inp_mouse();
    Vector2 sz = ui_measure(F.small, U.tooltip);
    Rectangle r = { m.x + 12, m.y + 18, sz.x + 16, sz.y + 10 };
    if (r.x + r.width > GetScreenWidth() - 4) r.x = GetScreenWidth() - 4 - r.width;
    if (r.y + r.height > GetScreenHeight() - 4) r.y = m.y - r.height - 8;
    ui_panel(r, T.surface_hi, true);
    ui_text(F.small, U.tooltip, r.x + 8, r.y + 5, T.text);
}

void ui_end_frame(void) {
    if (inp_released(MOUSE_BUTTON_LEFT)) U.active = 0;
    draw_tooltip();
    if (U.cursor != U.last_cursor) {
        SetMouseCursor(U.cursor);
        U.last_cursor = U.cursor;
    }
}

bool ui_hover(Rectangle r) { return CheckCollisionPointRec(inp_mouse(), r); }
void ui_set_cursor(int cursor) { U.cursor = cursor; }
void ui_tooltip(const char *text) { snprintf(U.tooltip, sizeof(U.tooltip), "%s", text); }
bool ui_text_focused(void) { return U.focus != 0; }
void ui_clear_focus(void) { U.focus = 0; }

static unsigned hash_id(const char *s, Rectangle r) {
    unsigned h = 2166136261u;
    for (; s && *s; s++) h = (h ^ (unsigned char)*s) * 16777619u;
    h = (h ^ (unsigned)(int)r.x) * 16777619u;
    h = (h ^ (unsigned)(int)r.y) * 16777619u;
    return h ? h : 1;
}

static bool click_logic(unsigned id, Rectangle r) {
    bool hover = ui_hover(r);
    if (hover && inp_pressed(MOUSE_BUTTON_LEFT)) U.active = id;
    return hover && U.active == id && inp_released(MOUSE_BUTTON_LEFT);
}

bool ui_clicked(Rectangle r, const char *name) {
    if (name) ui_register("item", name, NULL, r, true);
    return click_logic(hash_id("#area", r), r);
}

/* ---------------------------------------------------------------- text */

static float snap(float v) { return roundf(v * U.dpi) / U.dpi; }

Vector2 ui_measure(UIFont f, const char *s) { return MeasureTextEx(f.font, s, f.size, 0); }

void ui_text(UIFont f, const char *s, float x, float y, Color c) {
    DrawTextEx(f.font, s, (Vector2){ snap(x), snap(y) }, f.size, 0, c);
}

void ui_ellipsize(UIFont f, const char *s, float max_w, char *out, int outlen) {
    snprintf(out, outlen, "%s", s);
    if (ui_measure(f, out).x <= max_w) return;
    int len = (int)strlen(out);
    while (len > 0) {
        len--;
        while (len > 0 && ((unsigned char)out[len] & 0xC0) == 0x80) len--;
        if (len + 4 > outlen) continue;
        memcpy(out + len, "...", 4);
        if (ui_measure(f, out).x <= max_w) return;
    }
    out[0] = '\0';
}

void ui_text_in(UIFont f, const char *s, Rectangle r, int align, Color c) {
    char buf[1024];
    ui_ellipsize(f, s, r.width, buf, sizeof(buf));
    Vector2 sz = ui_measure(f, buf);
    float x = r.x;
    if (align == 1) x = r.x + (r.width - sz.x) / 2;
    else if (align == 2) x = r.x + r.width - sz.x;
    ui_text(f, buf, x, r.y + (r.height - f.size) / 2, c);
}

/* ---------------------------------------------------------------- shapes */

static void rrect(Rectangle r, float radius, Color c) {
    float m = fminf(r.width, r.height);
    if (m <= 0) return;
    DrawRectangleRounded(r, fminf(1.0f, 2 * radius / m), 8, c);
}

static void rrect_lines(Rectangle r, float radius, float thick, Color c) {
    float m = fminf(r.width, r.height);
    if (m <= 0) return;
    DrawRectangleRoundedLinesEx(r, fminf(1.0f, 2 * radius / m), 8, thick, c);
}

void ui_panel(Rectangle r, Color fill, bool border) {
    rrect(r, 8, fill);
    if (border) rrect_lines(r, 8, 1, T.border);
}

static Color shade(Color c, float k) {
    return (Color){ (unsigned char)fminf(255, c.r * k), (unsigned char)fminf(255, c.g * k),
                    (unsigned char)fminf(255, c.b * k), c.a };
}

/* ---------------------------------------------------------------- icons */

void ui_icon(int icon, Rectangle r, Color c) {
    float s = fminf(r.width, r.height);
    float x = r.x + (r.width - s) / 2, y = r.y + (r.height - s) / 2;
    float t = fmaxf(1.4f, s * 0.09f);
#define P(px, py) ((Vector2){ x + (px) * s, y + (py) * s })
#define L(ax, ay, bx, by) DrawLineEx(P(ax, ay), P(bx, by), t, c)
    switch (icon) {
    case ICON_FOLDER:
        rrect_lines((Rectangle){ x + 0.1f * s, y + 0.3f * s, 0.8f * s, 0.52f * s }, 2, t, c);
        L(0.12f, 0.31f, 0.12f, 0.2f); L(0.11f, 0.2f, 0.42f, 0.2f); L(0.41f, 0.2f, 0.5f, 0.31f);
        break;
    case ICON_PLUS:
        L(0.5f, 0.2f, 0.5f, 0.8f); L(0.2f, 0.5f, 0.8f, 0.5f);
        break;
    case ICON_X:
        L(0.27f, 0.27f, 0.73f, 0.73f); L(0.73f, 0.27f, 0.27f, 0.73f);
        break;
    case ICON_CHECK:
        L(0.2f, 0.52f, 0.42f, 0.73f); L(0.41f, 0.73f, 0.8f, 0.3f);
        break;
    case ICON_PLAY:
        DrawTriangle(P(0.32f, 0.2f), P(0.32f, 0.8f), P(0.8f, 0.5f), c);
        break;
    case ICON_BACK:
        L(0.8f, 0.5f, 0.22f, 0.5f); L(0.46f, 0.26f, 0.21f, 0.51f); L(0.21f, 0.49f, 0.46f, 0.74f);
        break;
    case ICON_ZOOM_IN:
    case ICON_ZOOM_OUT:
        DrawRing(P(0.43f, 0.43f), 0.26f * s - t, 0.26f * s, 0, 360, 32, c);
        L(0.62f, 0.62f, 0.84f, 0.84f);
        L(0.31f, 0.43f, 0.55f, 0.43f);
        if (icon == ICON_ZOOM_IN) L(0.43f, 0.31f, 0.43f, 0.55f);
        break;
    case ICON_FIT:
        L(0.15f, 0.35f, 0.15f, 0.15f); L(0.14f, 0.15f, 0.35f, 0.15f);
        L(0.65f, 0.15f, 0.86f, 0.15f); L(0.85f, 0.14f, 0.85f, 0.35f);
        L(0.85f, 0.65f, 0.85f, 0.86f); L(0.86f, 0.85f, 0.65f, 0.85f);
        L(0.35f, 0.85f, 0.14f, 0.85f); L(0.15f, 0.86f, 0.15f, 0.65f);
        break;
    case ICON_REFRESH:
        DrawRing(P(0.5f, 0.5f), 0.3f * s - t, 0.3f * s, 30, 300, 32, c);
        DrawTriangle(P(0.62f, 0.1f), P(0.6f, 0.38f), P(0.86f, 0.24f), c);
        break;
    case ICON_DOC:
        rrect_lines((Rectangle){ x + 0.22f * s, y + 0.12f * s, 0.56f * s, 0.76f * s }, 2, t, c);
        L(0.34f, 0.36f, 0.66f, 0.36f); L(0.34f, 0.5f, 0.66f, 0.5f); L(0.34f, 0.64f, 0.56f, 0.64f);
        break;
    case ICON_LIBRARY:
        rrect_lines((Rectangle){ x + 0.14f * s, y + 0.18f * s, 0.18f * s, 0.66f * s }, 1, t, c);
        rrect_lines((Rectangle){ x + 0.4f * s, y + 0.18f * s, 0.18f * s, 0.66f * s }, 1, t, c);
        L(0.66f, 0.24f, 0.82f, 0.2f); L(0.66f, 0.24f, 0.8f, 0.84f); L(0.82f, 0.2f, 0.92f, 0.8f);
        break;
    case ICON_SPARK: {   // audio waveform
        const float hs[] = { 0.2f, 0.44f, 0.62f, 0.36f, 0.24f };
        for (int i = 0; i < 5; i++) {
            float bx = 0.18f + i * 0.16f;
            L(bx, 0.5f - hs[i] / 2, bx, 0.5f + hs[i] / 2);
        }
        break;
    }
    case ICON_STOP:
        rrect((Rectangle){ x + 0.25f * s, y + 0.25f * s, 0.5f * s, 0.5f * s }, 2, c);
        break;
    case ICON_EXTERNAL:
        L(0.45f, 0.2f, 0.2f, 0.2f); L(0.2f, 0.19f, 0.2f, 0.81f); L(0.19f, 0.8f, 0.81f, 0.8f); L(0.8f, 0.81f, 0.8f, 0.55f);
        L(0.48f, 0.52f, 0.82f, 0.18f); L(0.58f, 0.18f, 0.83f, 0.18f); L(0.82f, 0.17f, 0.82f, 0.42f);
        break;
    case ICON_SLIDES:
        rrect_lines((Rectangle){ x + 0.12f * s, y + 0.18f * s, 0.76f * s, 0.5f * s }, 2, t, c);
        L(0.5f, 0.68f, 0.5f, 0.84f); L(0.34f, 0.84f, 0.66f, 0.84f);
        break;
    case ICON_COPY:
        rrect_lines((Rectangle){ x + 0.32f * s, y + 0.32f * s, 0.5f * s, 0.52f * s }, 2, t, c);
        L(0.2f, 0.66f, 0.2f, 0.18f); L(0.19f, 0.18f, 0.66f, 0.18f);
        break;
    case ICON_SIDEBAR:
        rrect_lines((Rectangle){ x + 0.12f * s, y + 0.2f * s, 0.76f * s, 0.6f * s }, 2, t, c);
        L(0.38f, 0.2f, 0.38f, 0.8f);
        break;
    case ICON_PAUSE:
        rrect((Rectangle){ x + 0.28f * s, y + 0.2f * s, 0.15f * s, 0.6f * s }, 1, c);
        rrect((Rectangle){ x + 0.57f * s, y + 0.2f * s, 0.15f * s, 0.6f * s }, 1, c);
        break;
    case ICON_VIDEO:
        rrect_lines((Rectangle){ x + 0.1f * s, y + 0.26f * s, 0.56f * s, 0.48f * s }, 2, t, c);
        DrawTriangle(P(0.7f, 0.5f), P(0.9f, 0.68f), P(0.9f, 0.32f), c);
        break;
    default:
        break;
    }
#undef L
#undef P
}

void ui_spinner(Vector2 center, float radius, Color c) {
    float a = fmodf((float)GetTime() * 360.0f, 360.0f);
    DrawRing(center, radius - 2, radius, a, a + 270, 24, c);
}

/* ---------------------------------------------------------------- widgets */

bool ui_button(Rectangle r, const char *label, int style, int icon) {
    unsigned id = hash_id(label, r);
    ui_register("button", label, NULL, r, true);
    bool hover = ui_hover(r);
    bool clicked = click_logic(id, r);
    bool pressed = U.active == id && hover;
    if (hover) ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);

    Color fill = BLANK, fg = T.text;
    bool border = false;
    switch (style) {
    case BTN_PRIMARY:
        fill = hover ? T.accent_hi : T.accent;
        fg = WHITE;
        break;
    case BTN_DANGER:
        fill = hover ? T.danger : shade(T.danger, 0.8f);
        fg = WHITE;
        break;
    case BTN_SECONDARY:
        fill = hover ? T.surface_hi : T.surface;
        border = true;
        break;
    default:
        fill = hover ? T.surface : BLANK;
        break;
    }
    if (pressed) fill = shade(fill, 0.88f);
    rrect(r, 6, fill);
    if (border) rrect_lines(r, 6, 1, T.border);

    float isz = icon ? 15 : 0, gap = (icon && label[0]) ? 8 : 0;
    float tw = ui_measure(F.bold, label).x;
    float total = isz + gap + tw;
    if (total > r.width - 16) total = r.width - 16;
    float x = r.x + (r.width - total) / 2;
    if (icon) ui_icon(icon, (Rectangle){ x, r.y + (r.height - isz) / 2, isz, isz }, fg);
    ui_text_in(F.bold, label, (Rectangle){ x + isz + gap, r.y, total - isz - gap + 1, r.height }, 0, fg);
    return clicked;
}

bool ui_icon_button(Rectangle r, int icon, const char *tooltip, bool enabled) {
    unsigned id = hash_id(tooltip, r);
    ui_register("icon", tooltip, NULL, r, enabled);
    bool hover = ui_hover(r);
    if (!enabled) {
        ui_icon(icon, (Rectangle){ r.x + (r.width - 16) / 2, r.y + (r.height - 16) / 2, 16, 16 }, T.faint);
        return false;
    }
    bool clicked = click_logic(id, r);
    if (hover) {
        ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
        rrect(r, 6, U.active == id ? T.surface_hi : T.surface);
        if (tooltip) ui_tooltip(tooltip);
    }
    ui_icon(icon, (Rectangle){ r.x + (r.width - 16) / 2, r.y + (r.height - 16) / 2, 16, 16 }, hover ? T.text : T.muted);
    return clicked;
}

bool ui_checkbox(Rectangle r, const char *label, bool *value) {
    unsigned id = hash_id(label, r);
    ui_register("checkbox", label, *value ? "on" : "off", r, true);
    bool hover = ui_hover(r);
    bool clicked = click_logic(id, r);
    if (hover) ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
    if (clicked) *value = !*value;

    Rectangle box = { r.x, r.y + (r.height - 18) / 2, 18, 18 };
    if (*value) {
        rrect(box, 5, hover ? T.accent_hi : T.accent);
        ui_icon(ICON_CHECK, (Rectangle){ box.x + 2, box.y + 2, 14, 14 }, WHITE);
    } else {
        rrect(box, 5, T.surface);
        rrect_lines(box, 5, 1, hover ? T.muted : T.border);
    }
    ui_text_in(F.ui, label, (Rectangle){ r.x + 28, r.y, r.width - 28, r.height }, 0, T.text);
    return clicked;
}

static void append_text(char *buf, int cap, const char *s) {
    int len = (int)strlen(buf);
    for (; *s && len < cap - 1; s++) {
        if (*s == '\n' || *s == '\r') continue;
        buf[len++] = *s;
    }
    buf[len] = '\0';
}

bool ui_textfield(Rectangle r, char *buf, int cap, const char *placeholder) {
    unsigned id = (unsigned)(uintptr_t)buf;
    bool hover = ui_hover(r);
    bool changed = false;
    ui_register("field", placeholder, buf, r, true);
    if (hover) ui_set_cursor(MOUSE_CURSOR_IBEAM);
    if (inp_pressed(MOUSE_BUTTON_LEFT)) {
        if (hover) {
            U.focus = id;
            snprintf(U.focus_label, sizeof(U.focus_label), "%s", placeholder ? placeholder : "");
        } else if (U.focus == id) U.focus = 0;
    }

    bool focused = U.focus == id;
    if (focused) {
        int ch;
        while ((ch = inp_char()) > 0) {
            int n;
            const char *u = CodepointToUTF8(ch, &n);
            int len = (int)strlen(buf);
            if (len + n < cap) {
                memcpy(buf + len, u, n);
                buf[len + n] = '\0';
                changed = true;
            }
        }
        bool mod = inp_mod();
        if (inp_key_pressed(KEY_BACKSPACE) || inp_key_repeat(KEY_BACKSPACE)) {
            int len = (int)strlen(buf);
            if (mod) len = 0;
            else if (len > 0) {
                len--;
                while (len > 0 && ((unsigned char)buf[len] & 0xC0) == 0x80) len--;
            }
            buf[len] = '\0';
            changed = true;
        }
        if (mod && inp_key_pressed(KEY_V)) {
            const char *clip = GetClipboardText();
            if (clip) {
                append_text(buf, cap, clip);
                changed = true;
            }
        }
        if (mod && inp_key_pressed(KEY_C)) SetClipboardText(buf);
        if (inp_key_pressed(KEY_ENTER) || inp_key_pressed(KEY_ESCAPE) || inp_key_pressed(KEY_TAB)) U.focus = 0;
    }

    rrect(r, 6, T.surface);
    rrect_lines(r, 6, focused ? 1.5f : 1, focused ? T.accent : (hover ? T.muted : T.border));

    Rectangle inner = { r.x + 10, r.y, r.width - 20, r.height };
    float ty = r.y + (r.height - F.ui.size) / 2;
    if (!buf[0] && !focused) {
        ui_text_in(F.ui, placeholder ? placeholder : "", inner, 0, T.faint);
    } else {
        // Keep the end of the text visible: paths are most informative at the tail
        float tw = ui_measure(F.ui, buf).x;
        float x = inner.x;
        if (tw > inner.width - 2) x = inner.x + inner.width - 2 - tw;
        BeginScissorMode((int)inner.x, (int)r.y, (int)inner.width, (int)r.height);
        ui_text(F.ui, buf, x, ty, T.text);
        if (focused && fmodf((float)GetTime(), 1.0f) < 0.6f) {
            DrawRectangleRec((Rectangle){ x + tw + 1, ty, 1.5f, F.ui.size }, T.accent);
        }
        EndScissorMode();
    }
    return changed;
}
