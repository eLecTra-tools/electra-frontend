// pdfview.c - Continuous-scroll PDF viewer widget backed by MuPDF
#include "pdfview.h"
#include "input.h"
#include "ui.h"

#include <mupdf/fitz.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PAGE_GAP 14.0f
#define PAGE_PAD 20.0f
#define MIN_ZOOM 0.2f
#define MAX_ZOOM 6.0f
#define MAX_TEX_SIDE 8192.0f
#define KEEP_AROUND 2        // pages kept as textures beyond the visible range
#define RERENDER_DELAY 0.15  // seconds a zoom must be stable before re-rasterizing
#define MAX_VISIBLE_LINKS 256

typedef struct {
    float x0, y0, x1, y1;    // relative to the page's top-left corner, in points
    char *uri;
    int target_page;         // internal destination, or -1 for external links
} Link;

typedef struct {
    float ox, oy, w, h;      // page bounds in points
    Texture2D tex;
    float tex_scale;
    bool links_loaded, failed;
    Link *links;
    int nlinks;
} Page;

struct PdfDoc {
    char path[2048];
    char title[512];
    fz_document *doc;
    int npages;
    Page *pages;
    float *offs;             // top of each page in view pixels (at current zoom)
    float total_h, max_w;
    float zoom, scroll, scroll_x;
    bool fit;
    int pending_page;
    int current;
    double zoom_changed;
    bool dragging_bar;
    float drag_off;
    PdfLinkInfo vis[MAX_VISIBLE_LINKS];
    int nvis;
    bool busy;
};

static fz_context *ctx;

bool pdf_init(void) {
    ctx = fz_new_context(NULL, NULL, FZ_STORE_DEFAULT);
    if (!ctx) return false;
    fz_try(ctx) fz_register_document_handlers(ctx);
    fz_catch(ctx) {
        fz_drop_context(ctx);
        ctx = NULL;
        return false;
    }
    return true;
}

void pdf_shutdown(void) {
    if (ctx) fz_drop_context(ctx);
    ctx = NULL;
}

PdfDoc *pdf_open(const char *path, char *err, int errlen) {
    fz_document *volatile doc = NULL;
    volatile int n = 0;
    fz_try(ctx) {
        doc = fz_open_document(ctx, path);
        n = fz_count_pages(ctx, doc);
    }
    fz_catch(ctx) {
        snprintf(err, errlen, "%s", fz_caught_message(ctx));
        if (doc) fz_drop_document(ctx, doc);
        return NULL;
    }
    if (n <= 0) {
        snprintf(err, errlen, "document has no pages");
        fz_drop_document(ctx, doc);
        return NULL;
    }

    PdfDoc *d = calloc(1, sizeof(*d));
    snprintf(d->path, sizeof(d->path), "%s", path);
    const char *base = strrchr(path, '/');
    snprintf(d->title, sizeof(d->title), "%s", base ? base + 1 : path);
    char *dot = strrchr(d->title, '.');
    if (dot && strcasecmp(dot, ".pdf") == 0) *dot = '\0';
    d->doc = doc;
    d->npages = n;
    d->pages = calloc(n, sizeof(Page));
    d->offs = calloc(n, sizeof(float));
    d->zoom = 1.0f;
    d->fit = true;
    d->pending_page = -1;

    for (int i = 0; i < n; i++) {
        Page *pg = &d->pages[i];
        fz_page *volatile page = NULL;
        pg->w = 612;
        pg->h = 792;
        fz_try(ctx) {
            page = fz_load_page(ctx, doc, i);
            fz_rect b = fz_bound_page(ctx, page);
            pg->ox = b.x0;
            pg->oy = b.y0;
            pg->w = b.x1 - b.x0;
            pg->h = b.y1 - b.y0;
        }
        fz_always(ctx) fz_drop_page(ctx, page);
        fz_catch(ctx) pg->failed = true;
        if (pg->w > d->max_w) d->max_w = pg->w;
    }
    return d;
}

static void free_links(Page *pg) {
    for (int i = 0; i < pg->nlinks; i++) free(pg->links[i].uri);
    free(pg->links);
    pg->links = NULL;
    pg->nlinks = 0;
}

void pdf_close(PdfDoc *d) {
    if (!d) return;
    for (int i = 0; i < d->npages; i++) {
        if (d->pages[i].tex.id) UnloadTexture(d->pages[i].tex);
        free_links(&d->pages[i]);
    }
    free(d->pages);
    free(d->offs);
    fz_drop_document(ctx, d->doc);
    free(d);
}

const char *pdf_path(const PdfDoc *d) { return d->path; }
const char *pdf_title(const PdfDoc *d) { return d->title; }
int pdf_page_count(const PdfDoc *d) { return d->npages; }
int pdf_current_page(const PdfDoc *d) { return d->current; }
float pdf_zoom(const PdfDoc *d) { return d->zoom; }
bool pdf_is_fit_width(const PdfDoc *d) { return d->fit; }
float pdf_scroll(const PdfDoc *d) { return d->scroll; }
void pdf_goto_page(PdfDoc *d, int page) { d->pending_page = page; }
void pdf_set_scroll(PdfDoc *d, float scroll) { d->scroll = scroll; d->pending_page = -1; }

int pdf_visible_links(const PdfDoc *d, PdfLinkInfo *out, int max) {
    int n = d->nvis < max ? d->nvis : max;
    memcpy(out, d->vis, sizeof(PdfLinkInfo) * n);
    return n;
}

bool pdf_busy(const PdfDoc *d) { return d->busy; }

static float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

void pdf_zoom_by(PdfDoc *d, float factor) {
    d->fit = false;
    d->zoom = clampf(d->zoom * factor, MIN_ZOOM, MAX_ZOOM);
    d->zoom_changed = GetTime();
}

void pdf_set_zoom(PdfDoc *d, float zoom) {
    d->fit = false;
    d->zoom = clampf(zoom, MIN_ZOOM, MAX_ZOOM);
    d->zoom_changed = GetTime();
}

void pdf_fit_width(PdfDoc *d) {
    d->fit = true;
    d->zoom_changed = GetTime();
}

static void load_links(PdfDoc *d, int i, fz_page *page) {
    Page *pg = &d->pages[i];
    fz_link *volatile links = NULL;
    pg->links_loaded = true;
    fz_try(ctx) {
        links = fz_load_links(ctx, page);
        int n = 0;
        for (fz_link *l = links; l; l = l->next) n++;
        pg->links = calloc(n ? n : 1, sizeof(Link));
        for (fz_link *l = links; l; l = l->next) {
            if (!l->uri) continue;
            Link *k = &pg->links[pg->nlinks++];
            k->x0 = l->rect.x0 - pg->ox;
            k->y0 = l->rect.y0 - pg->oy;
            k->x1 = l->rect.x1 - pg->ox;
            k->y1 = l->rect.y1 - pg->oy;
            k->uri = strdup(l->uri);
            k->target_page = -1;
            if (!fz_is_external_link(ctx, l->uri)) {
                float x, y;
                fz_location loc = fz_resolve_link(ctx, d->doc, l->uri, &x, &y);
                k->target_page = fz_page_number_from_location(ctx, d->doc, loc);
            }
        }
    }
    fz_always(ctx) fz_drop_link(ctx, links);
    fz_catch(ctx) { /* keep whatever links were collected */ }
}

static void render_page(PdfDoc *d, int i, float scale) {
    Page *pg = &d->pages[i];
    float side = fmaxf(pg->w, pg->h) * scale;
    if (side > MAX_TEX_SIDE) scale *= MAX_TEX_SIDE / side;

    fz_page *volatile page = NULL;
    fz_pixmap *volatile pix = NULL;
    fz_try(ctx) {
        page = fz_load_page(ctx, d->doc, i);
        pix = fz_new_pixmap_from_page(ctx, page, fz_scale(scale, scale), fz_device_rgb(ctx), 0);
        if (!pg->links_loaded) load_links(d, i, page);
    }
    fz_always(ctx) fz_drop_page(ctx, page);
    fz_catch(ctx) {
        pg->failed = true;
        if (pix) fz_drop_pixmap(ctx, pix);
        return;
    }

    int w = fz_pixmap_width(ctx, pix), h = fz_pixmap_height(ctx, pix);
    int n = fz_pixmap_components(ctx, pix);
    ptrdiff_t stride = fz_pixmap_stride(ctx, pix);
    unsigned char *src = fz_pixmap_samples(ctx, pix);
    unsigned char *rgb = malloc((size_t)w * h * 3);
    for (int y = 0; y < h; y++) {
        unsigned char *row = src + y * stride, *dst = rgb + (size_t)y * w * 3;
        if (n == 3) memcpy(dst, row, (size_t)w * 3);
        else for (int x = 0; x < w; x++) memcpy(dst + x * 3, row + x * n, 3);
    }
    fz_drop_pixmap(ctx, pix);

    Image img = { .data = rgb, .width = w, .height = h, .mipmaps = 1, .format = PIXELFORMAT_UNCOMPRESSED_R8G8B8 };
    if (pg->tex.id) UnloadTexture(pg->tex);
    pg->tex = LoadTextureFromImage(img);
    SetTextureFilter(pg->tex, TEXTURE_FILTER_BILINEAR);
    pg->tex_scale = scale;
    free(rgb);
}

static void layout(PdfDoc *d) {
    float y = PAGE_PAD;
    for (int i = 0; i < d->npages; i++) {
        d->offs[i] = y;
        y += d->pages[i].h * d->zoom + PAGE_GAP;
    }
    d->total_h = y - PAGE_GAP + PAGE_PAD;
}

PdfViewResult pdf_view(PdfDoc *d, Rectangle area, float dpi, bool input) {
    PdfViewResult res = { .hover_page = -1 };
    Vector2 mouse = inp_mouse();
    bool hover = input && CheckCollisionPointRec(mouse, area);

    if (d->fit) {
        float z = clampf((area.width - 2 * PAGE_PAD - 10) / d->max_w, MIN_ZOOM, MAX_ZOOM);
        if (fabsf(z - d->zoom) > 0.001f) {
            // keep the same relative position while the window is resized
            float frac = d->total_h > 0 ? d->scroll / d->total_h : -1;
            d->zoom = z;
            d->zoom_changed = GetTime();
            layout(d);
            if (frac >= 0) d->scroll = frac * d->total_h;
        }
    }
    layout(d);

    if (d->pending_page >= 0) {
        int p = d->pending_page < d->npages ? d->pending_page : d->npages - 1;
        d->scroll = d->offs[p] - PAGE_PAD / 2;
        d->pending_page = -1;
    }

    /* ---- input */
    if (hover) {
        Vector2 wheel = inp_wheel_v();
        bool mod = inp_mod();
        if (mod && wheel.y != 0) {
            float anchor = mouse.y - area.y;
            float frac = (d->scroll + anchor) / d->total_h;
            pdf_zoom_by(d, 1.0f + wheel.y * 0.08f);
            layout(d);
            d->scroll = frac * d->total_h - anchor;
        } else {
            d->scroll -= wheel.y * 48;
            d->scroll_x -= wheel.x * 48;
        }
    }
    if (input && !ui_text_focused()) {
        bool mod = inp_mod();
        if (inp_key_pressed(KEY_PAGE_DOWN) || inp_key_pressed(KEY_SPACE)) d->scroll += area.height * 0.9f;
        if (inp_key_pressed(KEY_PAGE_UP)) d->scroll -= area.height * 0.9f;
        if (inp_key_pressed(KEY_DOWN) || inp_key_repeat(KEY_DOWN)) d->scroll += 60;
        if (inp_key_pressed(KEY_UP) || inp_key_repeat(KEY_UP)) d->scroll -= 60;
        if (inp_key_pressed(KEY_HOME)) d->scroll = 0;
        if (inp_key_pressed(KEY_END)) d->scroll = d->total_h;
        if (inp_key_pressed(KEY_RIGHT) && !mod) d->pending_page = d->current + 1 < d->npages ? d->current + 1 : d->current;
        if (inp_key_pressed(KEY_LEFT) && !mod) d->pending_page = d->current > 0 ? d->current - 1 : 0;
        if (inp_key_pressed(KEY_EQUAL) || inp_key_pressed(KEY_KP_ADD)) pdf_zoom_by(d, 1.15f);
        if (inp_key_pressed(KEY_MINUS) || inp_key_pressed(KEY_KP_SUBTRACT)) pdf_zoom_by(d, 1 / 1.15f);
        if (inp_key_pressed(KEY_ZERO)) pdf_fit_width(d);
        layout(d);
    }

    float max_scroll = fmaxf(0, d->total_h - area.height);
    d->scroll = clampf(d->scroll, 0, max_scroll);
    float content_w = d->max_w * d->zoom + 2 * PAGE_PAD;
    float max_scroll_x = fmaxf(0, content_w - area.width);
    d->scroll_x = clampf(d->scroll_x, 0, max_scroll_x);
    float x_base = area.x + (content_w < area.width ? (area.width - content_w) / 2 : -d->scroll_x);

    /* ---- draw pages */
    BeginScissorMode((int)area.x, (int)area.y, (int)area.width, (int)area.height);
    DrawRectangleRec(area, T.page_bg);

    float want = d->zoom * dpi;
    bool zoom_stable = GetTime() - d->zoom_changed > RERENDER_DELAY;
    int first = -1, last = -1, rendered = 0;
    d->current = 0;
    d->nvis = 0;
    d->busy = false;
    for (int i = 0; i < d->npages; i++) {
        if (d->offs[i] <= d->scroll + area.height * 0.35f) d->current = i;
    }

    for (int i = 0; i < d->npages; i++) {
        Page *pg = &d->pages[i];
        float top = area.y + d->offs[i] - d->scroll;
        float ph = pg->h * d->zoom, pw = pg->w * d->zoom;
        if (top + ph < area.y || top > area.y + area.height) continue;
        if (first < 0) first = i;
        last = i;

        Rectangle pr = { x_base + PAGE_PAD + (d->max_w * d->zoom - pw) / 2, top, pw, ph };
        DrawRectangleRec((Rectangle){ pr.x + 1, pr.y + 3, pr.width, pr.height }, (Color){ 0, 0, 0, 90 });
        DrawRectangleRec(pr, WHITE);

        bool need = !pg->failed && (pg->tex.id == 0 || (zoom_stable && fabsf(pg->tex_scale - want) > 0.01f));
        if (need && rendered < 1) {
            render_page(d, i, want);
            rendered++;
        } else if (need) {
            d->busy = true;
        }
        if (pg->tex.id) {
            DrawTexturePro(pg->tex, (Rectangle){ 0, 0, (float)pg->tex.width, (float)pg->tex.height }, pr,
                           (Vector2){ 0, 0 }, 0, WHITE);
        } else if (pg->failed) {
            ui_text_in(F.ui, "Could not render this page", pr, 1, T.danger);
        }

        for (int k = 0; k < pg->nlinks; k++) {
            Link *l = &pg->links[k];
            Rectangle lr = { pr.x + l->x0 * d->zoom, pr.y + l->y0 * d->zoom,
                             (l->x1 - l->x0) * d->zoom, (l->y1 - l->y0) * d->zoom };
            bool on_screen = CheckCollisionRecs(lr, area);
            if (on_screen && d->nvis < MAX_VISIBLE_LINKS) {
                d->vis[d->nvis++] = (PdfLinkInfo){ i, lr, l->uri, l->target_page };
                ui_register("link", l->uri, NULL, lr, true);
            }
            if (!hover || !on_screen || !CheckCollisionPointRec(mouse, lr)) continue;
            DrawRectangleRec(lr, (Color){ T.accent.r, T.accent.g, T.accent.b, 40 });
            DrawRectangleRec((Rectangle){ lr.x, lr.y + lr.height - 1.5f, lr.width, 1.5f }, T.accent);
            ui_set_cursor(MOUSE_CURSOR_POINTING_HAND);
            if (l->target_page >= 0) res.hover_page = l->target_page;
            else res.hover_uri = l->uri;
            if (ui_clicked(lr, NULL)) {
                if (l->target_page >= 0) {
                    res.jumped = true;
                    res.prev_scroll = d->scroll;
                    d->pending_page = l->target_page;
                } else {
                    res.clicked_uri = l->uri;
                }
            }
        }
    }
    EndScissorMode();

    /* ---- release textures far from the viewport */
    for (int i = 0; i < d->npages; i++) {
        if (d->pages[i].tex.id && (i < first - KEEP_AROUND || i > last + KEEP_AROUND)) {
            UnloadTexture(d->pages[i].tex);
            d->pages[i].tex = (Texture2D){ 0 };
        }
    }

    /* ---- scrollbar */
    if (max_scroll > 0) {
        Rectangle track = { area.x + area.width - 10, area.y + 4, 6, area.height - 8 };
        float th = fmaxf(36, track.height * area.height / d->total_h);
        float ty = track.y + (track.height - th) * (d->scroll / max_scroll);
        Rectangle thumb = { track.x, ty, track.width, th };
        bool over = input && CheckCollisionPointRec(mouse, (Rectangle){ track.x - 6, track.y, 16, track.height });
        if (over && inp_pressed(MOUSE_BUTTON_LEFT)) {
            d->dragging_bar = true;
            d->drag_off = CheckCollisionPointRec(mouse, thumb) ? mouse.y - ty : th / 2;
        }
        if (!inp_down(MOUSE_BUTTON_LEFT)) d->dragging_bar = false;
        if (d->dragging_bar) {
            float t = (mouse.y - d->drag_off - track.y) / fmaxf(1, track.height - th);
            d->scroll = clampf(t, 0, 1) * max_scroll;
        }
        Color c = (over || d->dragging_bar) ? T.muted : T.faint;
        DrawRectangleRounded(thumb, 1.0f, 6, c);
    }
    return res;
}
