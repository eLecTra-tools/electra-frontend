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
    F.tiny  = load_font(BOLD_FONTS, 10, dpi);
}

void ui_unload_fonts(void) {
    unload_font(&F.ui);
    unload_font(&F.small);
    unload_font(&F.bold);
    unload_font(&F.title);
    unload_font(&F.mono);
    unload_font(&F.tiny);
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

// The part of the window a scrolled list may draw in. What it hides is not there for the pointer
// either: a row scrolled under a button must not take the button's clicks.
static Rectangle clip;
static bool clipped;

void ui_clip(Rectangle r) {
    clip = r;
    clipped = true;
    BeginScissorMode((int)r.x, (int)r.y, (int)r.width, (int)r.height);
}

void ui_unclip(void) {
    clipped = false;
    EndScissorMode();
}

bool ui_hover(Rectangle r) {
    Vector2 m = inp_mouse();
    return CheckCollisionPointRec(m, r) && (!clipped || CheckCollisionPointRec(m, clip));
}
void ui_set_cursor(int cursor) { U.cursor = cursor; }
void ui_tooltip(const char *text) { snprintf(U.tooltip, sizeof(U.tooltip), "%s", text); }
bool ui_text_focused(void) { return U.focus != 0; }
void ui_clear_focus(void) { U.focus = 0; }
void ui_focus_field(char *buf, const char *label) {
    U.focus = (unsigned)(uintptr_t)buf;   // the id ui_textfield gives the field
    snprintf(U.focus_label, sizeof(U.focus_label), "%s", label ? label : "");
}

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

/* ---------------------------------------------------------------- shapes
 *
 * The window has no MSAA (on a Retina screen the multisampled framebuffer alone costs ~200 MB), so
 * raylib's own curves and diagonals would be jagged. Instead, curved shapes are rasterized here on
 * the CPU with 8x8 supersampling into small cached coverage textures (white, alpha = coverage) and
 * drawn tinted at whole device pixels. Straight edges stay plain rectangles.
 */

typedef enum { SH_SEG, SH_ARC, SH_TRI, SH_RBOX } ShapeKind;

// Coordinates in pixels of the texture being rasterized
typedef struct {
    ShapeKind kind;
    float v[7];
    // SEG: ax ay bx by thickness (butt ends, like DrawLineEx)
    // ARC: cx cy r_in r_out from_deg to_deg (clockwise from +x, as DrawRing)
    // TRI: x0 y0 x1 y1 x2 y2
    // RBOX: x0 y0 x1 y1 radius stroke (0 = filled; else centered on the outline)
} Shape;

static bool shape_hit(const Shape *sh, float x, float y) {
    const float *v = sh->v;
    switch (sh->kind) {
    case SH_SEG: {
        float dx = v[2] - v[0], dy = v[3] - v[1], len = sqrtf(dx * dx + dy * dy);
        if (len <= 0) return false;
        float u = ((x - v[0]) * dx + (y - v[1]) * dy) / len;
        float w = ((x - v[0]) * dy - (y - v[1]) * dx) / len;
        return u >= 0 && u <= len && fabsf(w) <= v[4] / 2;
    }
    case SH_ARC: {
        float dx = x - v[0], dy = y - v[1], d = sqrtf(dx * dx + dy * dy);
        if (d < v[2] || d > v[3]) return false;
        if (v[5] - v[4] >= 360) return true;
        float a = atan2f(dy, dx) * RAD2DEG;
        return fmodf(a - v[4] + 720, 360) <= v[5] - v[4];
    }
    case SH_TRI: {
        float d0 = (v[2] - v[0]) * (y - v[1]) - (v[3] - v[1]) * (x - v[0]);
        float d1 = (v[4] - v[2]) * (y - v[3]) - (v[5] - v[3]) * (x - v[2]);
        float d2 = (v[0] - v[4]) * (y - v[5]) - (v[1] - v[5]) * (x - v[4]);
        return (d0 >= 0 && d1 >= 0 && d2 >= 0) || (d0 <= 0 && d1 <= 0 && d2 <= 0);
    }
    case SH_RBOX: {
        float cx = (v[0] + v[2]) / 2, cy = (v[1] + v[3]) / 2, r = v[4];
        float qx = fabsf(x - cx) - ((v[2] - v[0]) / 2 - r), qy = fabsf(y - cy) - ((v[3] - v[1]) / 2 - r);
        float ox = fmaxf(qx, 0), oy = fmaxf(qy, 0);
        float d = sqrtf(ox * ox + oy * oy) + fminf(fmaxf(qx, qy), 0) - r;
        return v[5] > 0 ? fabsf(d) <= v[5] / 2 : d <= 0;
    }
    }
    return false;
}

// Fraction of each pixel covered by the union of the shapes, sampled ss x ss times per pixel
static float *coverage(const Shape *shapes, int n, int w, int h, int ss) {
    float *cov = calloc((size_t)w * h, sizeof(float));
    // only pixels inside the shapes' bounds can be covered
    float bx0 = (float)w, by0 = (float)h, bx1 = 0, by1 = 0;
    for (int i = 0; i < n; i++) {
        const float *v = shapes[i].v;
        float x0, y0, x1, y1, m = 0;
        switch (shapes[i].kind) {
        case SH_ARC: x0 = v[0] - v[3]; x1 = v[0] + v[3]; y0 = v[1] - v[3]; y1 = v[1] + v[3]; break;
        case SH_TRI:
            x0 = fminf(v[0], fminf(v[2], v[4])); x1 = fmaxf(v[0], fmaxf(v[2], v[4]));
            y0 = fminf(v[1], fminf(v[3], v[5])); y1 = fmaxf(v[1], fmaxf(v[3], v[5]));
            break;
        default:   // SEG and RBOX: a rectangle plus half the stroke
            x0 = fminf(v[0], v[2]); x1 = fmaxf(v[0], v[2]); y0 = fminf(v[1], v[3]); y1 = fmaxf(v[1], v[3]);
            m = shapes[i].kind == SH_SEG ? v[4] : v[5];
            break;
        }
        bx0 = fminf(bx0, x0 - m); by0 = fminf(by0, y0 - m); bx1 = fmaxf(bx1, x1 + m); by1 = fmaxf(by1, y1 + m);
    }
    int px0 = (int)fmaxf(0, floorf(bx0)), py0 = (int)fmaxf(0, floorf(by0));
    int px1 = (int)fminf((float)w, ceilf(bx1)), py1 = (int)fminf((float)h, ceilf(by1));
    for (int y = py0; y < py1; y++) {
        for (int x = px0; x < px1; x++) {
            int hits = 0;
            for (int sy = 0; sy < ss; sy++) {
                for (int sx = 0; sx < ss; sx++) {
                    float fx = x + (sx + 0.5f) / ss, fy = y + (sy + 0.5f) / ss;
                    for (int i = 0; i < n; i++) {
                        if (shape_hit(&shapes[i], fx, fy)) {
                            hits++;
                            break;
                        }
                    }
                }
            }
            cov[y * w + x] = (float)hits / (ss * ss);
        }
    }
    return cov;
}

static Texture2D rasterize(const Shape *shapes, int n, int w, int h) {
    float *cov = coverage(shapes, n, w, h, 8);
    unsigned char *px = malloc((size_t)w * h * 4);
    for (int i = 0; i < w * h; i++) {
        unsigned char *p = px + (size_t)i * 4;
        p[0] = p[1] = p[2] = 255;
        p[3] = (unsigned char)(cov[i] * 255 + 0.5f);
    }
    free(cov);
    Image img = { .data = px, .width = w, .height = h, .mipmaps = 1, .format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8 };
    Texture2D t = LoadTextureFromImage(img);
    SetTextureFilter(t, TEXTURE_FILTER_BILINEAR);
    free(px);
    return t;
}

// Cached coverage textures: icons (kind = icon id, a = side in px), discs and rings
enum { TEX_DISC = -1, TEX_RING = -2, TEX_SPINNER = -3 };
#define MAX_SHAPE_TEX 160
static struct { int kind, a, b; Texture2D tex; } shape_tex[MAX_SHAPE_TEX];
static int nshape_tex;

static Texture2D *cached_tex(int kind, int a, int b) {
    for (int i = 0; i < nshape_tex; i++) {
        if (shape_tex[i].kind == kind && shape_tex[i].a == a && shape_tex[i].b == b) return &shape_tex[i].tex;
    }
    return NULL;
}

static Texture2D *cache_tex(int kind, int a, int b, Texture2D t) {
    if (nshape_tex == MAX_SHAPE_TEX) ui_unload_shapes();   // only if sizes keep changing; rebuilt on demand
    shape_tex[nshape_tex] = (typeof(shape_tex[0])){ kind, a, b, t };
    return &shape_tex[nshape_tex++].tex;
}

void ui_unload_shapes(void) {
    for (int i = 0; i < nshape_tex; i++) UnloadTexture(shape_tex[i].tex);
    nshape_tex = 0;
}

// A disc of radius r px, or a ring of thickness t px inside it (t = 0: disc); 2r x 2r pixels
static Texture2D round_tex(int r, int t) {
    Texture2D *c = cached_tex(t ? TEX_RING : TEX_DISC, r, t);
    if (c) return *c;
    Shape sh = { SH_ARC, { (float)r, (float)r, t ? (float)(r - t) : 0, (float)r, 0, 360 } };
    return *cache_tex(t ? TEX_RING : TEX_DISC, r, t, rasterize(&sh, 1, 2 * r, 2 * r));
}

static float dev(float v) { return roundf(v * U.dpi); }   // points -> whole device pixels

// Draws a part of a coverage texture at device-pixel coordinates
static void blit(Texture2D t, float sx, float sy, float w, float h, float x, float y, Color c) {
    float k = 1 / U.dpi;
    DrawTexturePro(t, (Rectangle){ sx, sy, w, h }, (Rectangle){ x * k, y * k, w * k, h * k }, (Vector2){ 0, 0 }, 0, c);
}

static void dev_rect(float x, float y, float w, float h, Color c) {
    if (w > 0 && h > 0) DrawRectangleRec((Rectangle){ x / U.dpi, y / U.dpi, w / U.dpi, h / U.dpi }, c);
}

// Rounded rectangle with the corner arcs anti-aliased; corners and edges never overlap, so
// translucent colors blend evenly
static void rrect_px(Rectangle r, float radius, float thick, Color c) {
    float x0 = dev(r.x), y0 = dev(r.y), x1 = dev(r.x + r.width), y1 = dev(r.y + r.height);
    float w = x1 - x0, h = y1 - y0;
    if (w <= 0 || h <= 0) return;
    int R = (int)fminf(dev(radius), floorf(fminf(w, h) / 2));
    int T = thick > 0 ? (int)fmaxf(1, dev(thick)) : 0;
    if (R < 1 || (T && R < T)) {   // square corners
        if (!T) dev_rect(x0, y0, w, h, c);
        else {
            dev_rect(x0, y0, w, T, c);
            dev_rect(x0, y1 - T, w, T, c);
            dev_rect(x0, y0 + T, T, h - 2 * T, c);
            dev_rect(x1 - T, y0 + T, T, h - 2 * T, c);
        }
        return;
    }
    Texture2D tex = round_tex(R, T);
    blit(tex, 0, 0, R, R, x0, y0, c);
    blit(tex, R, 0, R, R, x1 - R, y0, c);
    blit(tex, 0, R, R, R, x0, y1 - R, c);
    blit(tex, R, R, R, R, x1 - R, y1 - R, c);
    if (!T) {
        dev_rect(x0 + R, y0, w - 2 * R, R, c);
        dev_rect(x0, y0 + R, w, h - 2 * R, c);
        dev_rect(x0 + R, y1 - R, w - 2 * R, R, c);
    } else {
        dev_rect(x0 + R, y0, w - 2 * R, T, c);
        dev_rect(x0 + R, y1 - T, w - 2 * R, T, c);
        dev_rect(x0, y0 + R, T, h - 2 * R, c);
        dev_rect(x1 - T, y0 + R, T, h - 2 * R, c);
    }
}

void ui_rrect(Rectangle r, float radius, Color c) { rrect_px(r, radius, 0, c); }
// Outlines go around the rectangle, as raylib's DrawRectangleRoundedLinesEx draws them
static Rectangle grow(Rectangle r, float k) { return (Rectangle){ r.x - k, r.y - k, r.width + 2 * k, r.height + 2 * k }; }

void ui_rrect_lines(Rectangle r, float radius, float thick, Color c) { rrect_px(grow(r, thick), radius + thick, thick, c); }
void ui_rounded(Rectangle r, float roundness, Color c) { rrect_px(r, roundness * fminf(r.width, r.height) / 2, 0, c); }
void ui_rounded_lines(Rectangle r, float roundness, float thick, Color c) {
    ui_rrect_lines(r, roundness * fminf(r.width, r.height) / 2, thick, c);
}

void ui_circle(Vector2 center, float radius, Color c) {
    rrect_px((Rectangle){ center.x - radius, center.y - radius, 2 * radius, 2 * radius }, radius, 0, c);
}

void ui_ring(Vector2 center, float radius, float thick, Color c) {
    rrect_px((Rectangle){ center.x - radius, center.y - radius, 2 * radius, 2 * radius }, radius, thick, c);   // inside, like DrawRing
}

static void rrect(Rectangle r, float radius, Color c) { rrect_px(r, radius, 0, c); }

static void rrect_lines(Rectangle r, float radius, float thick, Color c) { ui_rrect_lines(r, radius, thick, c); }

void ui_panel(Rectangle r, Color fill, bool border) {
    rrect(r, 8, fill);
    if (border) rrect_lines(r, 8, 1, T.border);
}

static Color shade(Color c, float k) {
    return (Color){ (unsigned char)fminf(255, c.r * k), (unsigned char)fminf(255, c.g * k),
                    (unsigned char)fminf(255, c.b * k), c.a };
}

/* ---------------------------------------------------------------- icons */

// The icon's shapes in an S x S pixel box
static int icon_shapes(int icon, float S, float dpi, Shape *out) {
    int n = 0;
    float t = fmaxf(1.4f * dpi, S * 0.09f);   // stroke width
#define P(v) ((v) * S)
#define L(ax, ay, bx, by) out[n++] = (Shape){ SH_SEG, { P(ax), P(ay), P(bx), P(by), t } }
#define BOX(bx, by, bw, bh, rad, stroke) \
    out[n++] = (Shape){ SH_RBOX, { P(bx), P(by), P((bx) + (bw)), P((by) + (bh)), (rad) * dpi, (stroke) } }
#define TRI(ax, ay, bx, by, cx, cy) out[n++] = (Shape){ SH_TRI, { P(ax), P(ay), P(bx), P(by), P(cx), P(cy) } }
#define ARC(cx, cy, rad, a0, a1) out[n++] = (Shape){ SH_ARC, { P(cx), P(cy), P(rad) - t, P(rad), a0, a1 } }
    switch (icon) {
    case ICON_FOLDER:
        BOX(0.1f, 0.3f, 0.8f, 0.52f, 2, t);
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
        TRI(0.32f, 0.2f, 0.32f, 0.8f, 0.8f, 0.5f);
        break;
    case ICON_BACK:
        L(0.8f, 0.5f, 0.22f, 0.5f); L(0.46f, 0.26f, 0.21f, 0.51f); L(0.21f, 0.49f, 0.46f, 0.74f);
        break;
    case ICON_ZOOM_IN:
    case ICON_ZOOM_OUT:
        ARC(0.43f, 0.43f, 0.26f, 0, 360);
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
        ARC(0.5f, 0.5f, 0.3f, 30, 300);
        TRI(0.62f, 0.1f, 0.6f, 0.38f, 0.86f, 0.24f);
        break;
    case ICON_DOC:
        BOX(0.22f, 0.12f, 0.56f, 0.76f, 2, t);
        L(0.34f, 0.36f, 0.66f, 0.36f); L(0.34f, 0.5f, 0.66f, 0.5f); L(0.34f, 0.64f, 0.56f, 0.64f);
        break;
    case ICON_LIBRARY:
        BOX(0.14f, 0.18f, 0.18f, 0.66f, 1, t);
        BOX(0.4f, 0.18f, 0.18f, 0.66f, 1, t);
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
        BOX(0.25f, 0.25f, 0.5f, 0.5f, 2, 0);
        break;
    case ICON_EXTERNAL:
        L(0.45f, 0.2f, 0.2f, 0.2f); L(0.2f, 0.19f, 0.2f, 0.81f); L(0.19f, 0.8f, 0.81f, 0.8f); L(0.8f, 0.81f, 0.8f, 0.55f);
        L(0.48f, 0.52f, 0.82f, 0.18f); L(0.58f, 0.18f, 0.83f, 0.18f); L(0.82f, 0.17f, 0.82f, 0.42f);
        break;
    case ICON_SLIDES:
        BOX(0.12f, 0.18f, 0.76f, 0.5f, 2, t);
        L(0.5f, 0.68f, 0.5f, 0.84f); L(0.34f, 0.84f, 0.66f, 0.84f);
        break;
    case ICON_COPY:
        BOX(0.32f, 0.32f, 0.5f, 0.52f, 2, t);
        L(0.2f, 0.66f, 0.2f, 0.18f); L(0.19f, 0.18f, 0.66f, 0.18f);
        break;
    case ICON_SIDEBAR:
        BOX(0.12f, 0.2f, 0.76f, 0.6f, 2, t);
        L(0.38f, 0.2f, 0.38f, 0.8f);
        break;
    case ICON_SPLIT:
        BOX(0.12f, 0.2f, 0.76f, 0.6f, 2, t);
        L(0.5f, 0.2f, 0.5f, 0.8f);
        break;
    case ICON_LIST:   // a table of contents
        for (int i = 0; i < 3; i++) {
            float y = 0.27f + 0.23f * i, x = i ? 0.3f : 0.14f;
            L(x, y, 0.86f, y);
        }
        break;
    case ICON_PAUSE:
        BOX(0.28f, 0.2f, 0.15f, 0.6f, 1, 0);
        BOX(0.57f, 0.2f, 0.15f, 0.6f, 1, 0);
        break;
    case ICON_VIDEO:
        BOX(0.1f, 0.26f, 0.56f, 0.48f, 2, t);
        TRI(0.7f, 0.5f, 0.9f, 0.68f, 0.9f, 0.32f);
        break;
    case ICON_REWIND:   // counterclockwise: the arrow at the top points left (mirror of ICON_FORWARD)
        ARC(0.5f, 0.54f, 0.36f, -88, 215);
        TRI(0.55f, 0.07f, 0.55f, 0.35f, 0.33f, 0.21f);
        break;
    case ICON_FORWARD:
        ARC(0.5f, 0.54f, 0.36f, -35, 268);
        TRI(0.45f, 0.07f, 0.45f, 0.35f, 0.67f, 0.21f);
        break;
    case ICON_COURSES:   // graduation cap
        L(0.06f, 0.4f, 0.5f, 0.2f); L(0.5f, 0.2f, 0.94f, 0.4f); L(0.94f, 0.4f, 0.5f, 0.6f); L(0.5f, 0.6f, 0.06f, 0.4f);
        L(0.26f, 0.5f, 0.26f, 0.7f); L(0.74f, 0.5f, 0.74f, 0.7f); L(0.25f, 0.7f, 0.51f, 0.8f); L(0.49f, 0.8f, 0.75f, 0.7f);
        L(0.88f, 0.43f, 0.88f, 0.68f);
        break;
    case ICON_DOWNLOAD:   // arrow into a tray
        L(0.5f, 0.14f, 0.5f, 0.62f); L(0.29f, 0.42f, 0.51f, 0.63f); L(0.49f, 0.63f, 0.71f, 0.42f);
        L(0.16f, 0.62f, 0.16f, 0.84f); L(0.15f, 0.84f, 0.85f, 0.84f); L(0.84f, 0.84f, 0.84f, 0.62f);
        break;
    case ICON_CHEVRON:
        L(0.38f, 0.22f, 0.66f, 0.5f); L(0.66f, 0.5f, 0.38f, 0.78f);
        break;
    case ICON_SEARCH:   // a magnifier
        ARC(0.43f, 0.43f, 0.26f, 0, 360);
        L(0.62f, 0.62f, 0.84f, 0.84f);
        break;
    case ICON_UP:
        L(0.24f, 0.64f, 0.5f, 0.36f); L(0.5f, 0.36f, 0.76f, 0.64f);
        break;
    case ICON_DOWN:
        L(0.24f, 0.36f, 0.5f, 0.64f); L(0.5f, 0.64f, 0.76f, 0.36f);
        break;
    case ICON_TRASH:   // a lid with a handle over a can with two grooves
        L(0.16f, 0.27f, 0.84f, 0.27f);
        L(0.39f, 0.27f, 0.42f, 0.15f); L(0.41f, 0.15f, 0.59f, 0.15f); L(0.58f, 0.15f, 0.61f, 0.27f);
        L(0.25f, 0.28f, 0.3f, 0.86f); L(0.29f, 0.86f, 0.71f, 0.86f); L(0.7f, 0.86f, 0.75f, 0.28f);
        L(0.43f, 0.42f, 0.44f, 0.72f); L(0.57f, 0.42f, 0.56f, 0.72f);
        break;
    case ICON_GEAR:   // a ring with six teeth around a hub (9 shapes; the buffers hold 16)
        ARC(0.5f, 0.5f, 0.27f, 0, 360);
        ARC(0.5f, 0.5f, 0.1f, 0, 360);
        for (int k = 0; k < 6; k++) {
            float a = k * 3.14159265f / 3, ca = cosf(a), sa = sinf(a);
            L(0.5f + 0.28f * ca, 0.5f + 0.28f * sa, 0.5f + 0.42f * ca, 0.5f + 0.42f * sa);
        }
        break;
    default:
        break;
    }
#undef ARC
#undef TRI
#undef BOX
#undef L
#undef P
    return n;
}

void ui_icon(int icon, Rectangle r, Color c) {
    float s = fminf(r.width, r.height);
    int S = (int)dev(s);
    if (S <= 0 || icon == ICON_NONE) return;
    Texture2D *t = cached_tex(icon, S, 0);
    if (!t) {
        Shape sh[16];
        int n = icon_shapes(icon, (float)S, U.dpi, sh);
        t = cache_tex(icon, S, 0, rasterize(sh, n, S, S));
    }
    blit(*t, 0, 0, S, S, dev(r.x + r.width / 2) - S / 2, dev(r.y + r.height / 2) - S / 2, c);
}

// Paints color c with coverage cov over the image (non-premultiplied RGBA floats)
static void paint(float *img, const float *cov, int npx, Color c, float alpha) {
    for (int i = 0; i < npx; i++) {
        float a = cov[i] * alpha, *p = img + i * 4;
        float out = a + p[3] * (1 - a);
        if (out <= 0) continue;
        p[0] = (c.r / 255.0f * a + p[0] * p[3] * (1 - a)) / out;
        p[1] = (c.g / 255.0f * a + p[1] * p[3] * (1 - a)) / out;
        p[2] = (c.b / 255.0f * a + p[2] * p[3] * (1 - a)) / out;
        p[3] = out;
    }
}

// Separable box blur with running sums, three passes each way (close to a gaussian)
static void blur(float *v, int w, int h, int r) {
    int len = w > h ? w : h;
    float *line = malloc(sizeof(float) * len), *out = malloc(sizeof(float) * len);
    for (int pass = 0; pass < 6; pass++) {
        bool horiz = pass % 2 == 0;
        int nlines = horiz ? h : w, n = horiz ? w : h, step = horiz ? 1 : w;
        for (int l = 0; l < nlines; l++) {
            float *base = v + (horiz ? l * w : l);
            for (int i = 0; i < n; i++) line[i] = base[i * step];
            float sum = 0;
            for (int i = 0; i <= r && i < n; i++) sum += line[i];
            for (int i = 0; i < n; i++) {
                out[i] = sum / (2 * r + 1);
                if (i + r + 1 < n) sum += line[i + r + 1];
                if (i - r >= 0) sum -= line[i - r];
            }
            for (int i = 0; i < n; i++) base[i * step] = out[i];
        }
    }
    free(line);
    free(out);
}

Image ui_app_icon(int size) {
    // the sidebar logo, on the macOS icon grid (body 824/1024 of the canvas) with a soft shadow
    float n = (float)size, body = n * 824 / 1024, x0 = (n - body) / 2, y0 = x0 * 0.9f;
    float radius = 0.35f * body / 2;   // the logo's roundness
    float *img = calloc((size_t)size * size * 4, sizeof(float));

    Shape box = { SH_RBOX, { x0, y0 + n * 0.012f, x0 + body, y0 + body + n * 0.012f, radius, 0 } };
    float *cov = coverage(&box, 1, size, size, 1);   // blurred anyway
    blur(cov, size, size, (int)(n * 0.012f) + 1);
    paint(img, cov, size * size, BLACK, 0.45f);
    free(cov);

    box.v[1] = y0;
    box.v[3] = y0 + body;
    cov = coverage(&box, 1, size, size, 3);
    paint(img, cov, size * size, T.accent, 1);
    free(cov);

    // the waveform glyph, inset like in the sidebar (7 of 32 points on each side)
    float g = body * 18 / 32;
    Shape glyph[16];
    int ng = icon_shapes(ICON_SPARK, g, 1, glyph);
    for (int i = 0; i < ng; i++) {   // SEG: ax ay bx by -> move into place
        glyph[i].v[0] += x0 + (body - g) / 2;
        glyph[i].v[2] += x0 + (body - g) / 2;
        glyph[i].v[1] += y0 + (body - g) / 2;
        glyph[i].v[3] += y0 + (body - g) / 2;
    }
    cov = coverage(glyph, ng, size, size, 4);
    paint(img, cov, size * size, WHITE, 1);
    free(cov);

    unsigned char *px = malloc((size_t)size * size * 4);
    for (int i = 0; i < size * size * 4; i++) px[i] = (unsigned char)(fminf(1, fmaxf(0, img[i])) * 255 + 0.5f);
    free(img);
    return (Image){ .data = px, .width = size, .height = size, .mipmaps = 1, .format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8 };
}

void ui_spinner(Vector2 center, float radius, Color c) {
    int R = (int)dev(radius), T = (int)dev(2);
    Texture2D *t = cached_tex(TEX_SPINNER, R, T);
    if (!t) {
        Shape sh = { SH_ARC, { (float)R, (float)R, (float)(R - T), (float)R, 0, 270 } };
        t = cache_tex(TEX_SPINNER, R, T, rasterize(&sh, 1, 2 * R, 2 * R));
    }
    float a = fmodf((float)GetTime() * 360.0f, 360.0f);
    DrawTexturePro(*t, (Rectangle){ 0, 0, 2.0f * R, 2.0f * R }, (Rectangle){ center.x, center.y, 2 * R / U.dpi, 2 * R / U.dpi },
                   (Vector2){ R / U.dpi, R / U.dpi }, a, c);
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
        if (clipped) BeginScissorMode((int)clip.x, (int)clip.y, (int)clip.width, (int)clip.height);   // the list the field is in
    }
    return changed;
}
