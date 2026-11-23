// pdfview.c - Continuous-scroll PDF viewer widget backed by MuPDF
#include "pdfview.h"
#include "input.h"
#include "ui.h"

#include <mupdf/fitz.h>
#include <math.h>
#include <pthread.h>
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
#define MAX_REQ 16           // pages the renderer is asked for at once

typedef struct {
    float x0, y0, x1, y1;    // relative to the page's top-left corner, in points
    char *uri;
    int target_page;         // internal destination, or -1 for external links
} Link;

// A page rasterized by the render thread, waiting for the main thread to upload it
typedef struct Rendered {
    struct Rendered *next;
    int page;
    float scale;
    int w, h;
    unsigned char *rgba;     // NULL if rendering failed
    Link *links;             // set the first time a page is rendered
    int nlinks;
    bool has_links;
} Rendered;

// Main thread only, except the bounds, which are fixed after pdf_open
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
    bool elastic;            // last scrolled by trackpad: may overshoot the ends and spring back
    bool animating;          // easing towards scroll_goal (keyboard paging)
    float scroll_goal;
    bool fit;
    int pending_page;
    int current;
    double zoom_changed;
    Rectangle view_area;     // where the document was drawn last frame (anchors toolbar/key zoom)
    bool dragging_bar;
    float drag_off;
    PdfLinkInfo vis[MAX_VISIBLE_LINKS];
    int nvis;
    bool busy;

    // Render thread: the only user of `doc` after pdf_open, through its own cloned context
    pthread_t thread;
    bool thread_started;
    fz_context *wctx;
    bool *links_sent;        // render thread only
    pthread_mutex_t lock;
    pthread_cond_t wake;
    // ---- protected by lock
    bool quit;
    int req[MAX_REQ], nreq;  // wanted pages, most urgent first
    float req_scale;
    int work_page;           // being rendered, or -1
    float work_scale;
    Rendered *done;          // finished pages, newest first
};

static void *render_main(void *arg);

static fz_context *ctx;   // main thread; render threads use clones of it
static pthread_mutex_t fz_mutex[FZ_LOCK_MAX];

static void fz_lock_cb(void *user, int lock) { pthread_mutex_lock(&fz_mutex[lock]); }
static void fz_unlock_cb(void *user, int lock) { pthread_mutex_unlock(&fz_mutex[lock]); }

bool pdf_init(void) {
    for (int i = 0; i < FZ_LOCK_MAX; i++) pthread_mutex_init(&fz_mutex[i], NULL);
    fz_locks_context locks = { NULL, fz_lock_cb, fz_unlock_cb };
    ctx = fz_new_context(NULL, &locks, FZ_STORE_DEFAULT);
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

    d->links_sent = calloc(n, sizeof(bool));
    d->work_page = -1;
    pthread_mutex_init(&d->lock, NULL);
    pthread_cond_init(&d->wake, NULL);
    d->wctx = fz_clone_context(ctx);
    if (!d->wctx || pthread_create(&d->thread, NULL, render_main, d) != 0) {
        snprintf(err, errlen, "cannot start the page renderer");
        pdf_close(d);
        return NULL;
    }
    d->thread_started = true;
    return d;
}

static void free_links(Page *pg) {
    for (int i = 0; i < pg->nlinks; i++) free(pg->links[i].uri);
    free(pg->links);
    pg->links = NULL;
    pg->nlinks = 0;
}

static void free_rendered(Rendered *r) {
    while (r) {
        Rendered *next = r->next;
        free(r->rgba);
        for (int i = 0; i < r->nlinks; i++) free(r->links[i].uri);
        free(r->links);
        free(r);
        r = next;
    }
}

void pdf_close(PdfDoc *d) {
    if (!d) return;
    if (d->thread_started) {
        pthread_mutex_lock(&d->lock);
        d->quit = true;
        pthread_cond_signal(&d->wake);
        pthread_mutex_unlock(&d->lock);
        pthread_join(d->thread, NULL);
    }
    if (d->wctx) fz_drop_context(d->wctx);
    free_rendered(d->done);
    free(d->links_sent);
    pthread_mutex_destroy(&d->lock);
    pthread_cond_destroy(&d->wake);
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
float pdf_scroll_x(const PdfDoc *d) { return d->scroll_x; }
void pdf_goto_page(PdfDoc *d, int page) { d->pending_page = page; }
void pdf_set_scroll(PdfDoc *d, float scroll) {
    d->scroll = scroll;
    d->pending_page = -1;
    d->elastic = d->animating = false;
}

int pdf_visible_links(const PdfDoc *d, PdfLinkInfo *out, int max) {
    int n = d->nvis < max ? d->nvis : max;
    memcpy(out, d->vis, sizeof(PdfLinkInfo) * n);
    return n;
}

bool pdf_busy(const PdfDoc *d) { return d->busy || d->animating || d->elastic; }

static float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

static void layout(PdfDoc *d);

// Zooms keeping the document point under p (screen coordinates) fixed on screen
static void zoom_at(PdfDoc *d, Rectangle area, Vector2 p, float zoom) {
    float z0 = d->zoom, z1 = clampf(zoom, MIN_ZOOM, MAX_ZOOM);
    d->fit = false;
    d->zoom_changed = GetTime();
    if (z1 == z0) return;

    // vertically: the page under the point and the offset inside it, in page points (gaps don't scale)
    float y = d->scroll + (p.y - area.y);
    int i = 0;
    while (i + 1 < d->npages && d->offs[i + 1] <= y) i++;
    float py = (y - d->offs[i]) / z0;
    // horizontally: the point relative to the page column, in page points
    float cw0 = d->max_w * z0 + 2 * PAGE_PAD;
    float xb0 = area.x + (cw0 < area.width ? (area.width - cw0) / 2 : -d->scroll_x);
    float px = (p.x - xb0 - PAGE_PAD) / z0;

    d->zoom = z1;
    layout(d);
    d->scroll = d->offs[i] + py * z1 - (p.y - area.y);
    d->scroll_x = PAGE_PAD + px * z1 - (p.x - area.x);   // clamped (or centered) when drawing
    d->elastic = d->animating = false;
}

static Vector2 view_center(const PdfDoc *d) {
    return (Vector2){ d->view_area.x + d->view_area.width / 2, d->view_area.y + d->view_area.height / 2 };
}

void pdf_zoom_by(PdfDoc *d, float factor) { zoom_at(d, d->view_area, view_center(d), d->zoom * factor); }

void pdf_set_zoom(PdfDoc *d, float zoom) { zoom_at(d, d->view_area, view_center(d), zoom); }

void pdf_fit_width(PdfDoc *d) {
    d->fit = true;
    d->zoom_changed = GetTime();
}

/* ---------------------------------------------------------------- render thread */

static void load_links(PdfDoc *d, fz_context *c, int i, fz_page *page, Rendered *r) {
    const Page *pg = &d->pages[i];
    fz_link *volatile links = NULL;
    r->has_links = true;
    fz_try(c) {
        links = fz_load_links(c, page);
        int n = 0;
        for (fz_link *l = links; l; l = l->next) n++;
        r->links = calloc(n ? n : 1, sizeof(Link));
        for (fz_link *l = links; l; l = l->next) {
            if (!l->uri) continue;
            Link *k = &r->links[r->nlinks++];
            k->x0 = l->rect.x0 - pg->ox;
            k->y0 = l->rect.y0 - pg->oy;
            k->x1 = l->rect.x1 - pg->ox;
            k->y1 = l->rect.y1 - pg->oy;
            k->uri = strdup(l->uri);
            k->target_page = -1;
            if (!fz_is_external_link(c, l->uri)) {
                float x, y;
                fz_location loc = fz_resolve_link(c, d->doc, l->uri, &x, &y);
                k->target_page = fz_page_number_from_location(c, d->doc, loc);
            }
        }
    }
    fz_always(c) fz_drop_link(c, links);
    fz_catch(c) { /* keep whatever links were collected */ }
}

// Rasterizes page i to opaque RGBA (uploads faster than RGB)
static Rendered *render_page(PdfDoc *d, fz_context *c, int i, float scale, bool want_links) {
    const Page *pg = &d->pages[i];
    float side = fmaxf(pg->w, pg->h) * scale;
    if (side > MAX_TEX_SIDE) scale *= MAX_TEX_SIDE / side;
    Rendered *r = calloc(1, sizeof(*r));
    r->page = i;
    r->scale = scale;

    fz_page *volatile page = NULL;
    fz_pixmap *volatile pix = NULL;
    fz_device *volatile dev = NULL;
    fz_try(c) {
        page = fz_load_page(c, d->doc, i);
        fz_matrix m = fz_scale(scale, scale);
        fz_irect box = fz_round_rect(fz_transform_rect(fz_bound_page(c, page), m));
        pix = fz_new_pixmap_with_bbox(c, fz_device_rgb(c), box, NULL, 1);
        fz_clear_pixmap_with_value(c, pix, 255);   // white and opaque
        dev = fz_new_draw_device(c, fz_identity, pix);
        fz_run_page(c, page, dev, m, NULL);
        fz_close_device(c, dev);
        if (want_links) load_links(d, c, i, page, r);
    }
    fz_always(c) {
        fz_drop_device(c, dev);
        fz_drop_page(c, page);
    }
    fz_catch(c) {
        if (pix) fz_drop_pixmap(c, pix);
        return r;   // rgba == NULL: failed
    }

    r->w = fz_pixmap_width(c, pix);
    r->h = fz_pixmap_height(c, pix);
    ptrdiff_t stride = fz_pixmap_stride(c, pix);
    unsigned char *src = fz_pixmap_samples(c, pix);
    r->rgba = malloc((size_t)r->w * r->h * 4);
    if (r->rgba) {
        for (int y = 0; y < r->h; y++) memcpy(r->rgba + (size_t)y * r->w * 4, src + y * stride, (size_t)r->w * 4);
    }
    fz_drop_pixmap(c, pix);
    return r;
}

static void *render_main(void *arg) {
    PdfDoc *d = arg;
    for (;;) {
        pthread_mutex_lock(&d->lock);
        while (!d->quit && d->nreq == 0) pthread_cond_wait(&d->wake, &d->lock);
        if (d->quit) {
            pthread_mutex_unlock(&d->lock);
            break;
        }
        int page = d->req[0];
        float scale = d->req_scale;
        memmove(d->req, d->req + 1, sizeof(int) * --d->nreq);
        d->work_page = page;
        d->work_scale = scale;
        pthread_mutex_unlock(&d->lock);

        bool want_links = !d->links_sent[page];
        d->links_sent[page] = true;
        Rendered *r = render_page(d, d->wctx, page, scale, want_links);

        pthread_mutex_lock(&d->lock);
        r->next = d->done;
        d->done = r;
        d->work_page = -1;
        pthread_mutex_unlock(&d->lock);
    }
    return NULL;
}

/* ---------------------------------------------------------------- main thread side */

// Uploads finished pages; returns true if anything arrived
static bool collect_rendered(PdfDoc *d, float want) {
    pthread_mutex_lock(&d->lock);
    Rendered *list = d->done;
    d->done = NULL;
    pthread_mutex_unlock(&d->lock);
    bool any = list != NULL;
    for (Rendered *r = list; r; r = r->next) {
        Page *pg = &d->pages[r->page];
        if (r->has_links && !pg->links_loaded) {
            pg->links = r->links;
            pg->nlinks = r->nlinks;
            pg->links_loaded = true;
            r->links = NULL;
            r->nlinks = 0;
        }
        if (!r->rgba) {
            pg->failed = true;
            continue;
        }
        // keep whichever texture is closer to the wanted resolution
        if (pg->tex.id && fabsf(pg->tex_scale - want) <= fabsf(r->scale - want)) continue;
        Image img = { .data = r->rgba, .width = r->w, .height = r->h, .mipmaps = 1,
                      .format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8 };
        if (pg->tex.id) UnloadTexture(pg->tex);
        pg->tex = LoadTextureFromImage(img);
        SetTextureFilter(pg->tex, TEXTURE_FILTER_BILINEAR);
        pg->tex_scale = r->scale;
    }
    free_rendered(list);
    return any;
}

// Replaces the render queue with the pages needed now; returns true while any of them is missing
static bool request_pages(PdfDoc *d, const int *pages, int n, float want, bool zoom_stable) {
    int req[MAX_REQ], nreq = 0;
    bool missing = false;
    pthread_mutex_lock(&d->lock);
    for (int k = 0; k < n && nreq < MAX_REQ; k++) {
        int i = pages[k];
        if (i < 0 || i >= d->npages) continue;
        Page *pg = &d->pages[i];
        bool need = !pg->failed && (pg->tex.id == 0 || (zoom_stable && fabsf(pg->tex_scale - want) > 0.01f));
        if (!need) continue;
        missing = true;
        if (d->work_page == i && fabsf(d->work_scale - want) < 0.01f) continue;   // already on it
        bool dup = false;
        for (Rendered *r = d->done; r && !dup; r = r->next) dup = r->page == i && fabsf(r->scale - want) < 0.01f;
        if (!dup) req[nreq++] = i;
    }
    memcpy(d->req, req, sizeof(int) * nreq);
    d->nreq = nreq;
    d->req_scale = want;
    if (nreq) pthread_cond_signal(&d->wake);
    if (d->work_page >= 0) missing = true;
    pthread_mutex_unlock(&d->lock);
    return missing;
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
    d->view_area = area;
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
        d->elastic = d->animating = false;
    }

    /* ---- input */
    float max_scroll = fmaxf(0, d->total_h - area.height);
    if (hover) {
        Vector2 wheel = inp_scroll();
        float pinch = inp_magnify();
        bool mod = inp_mod();
        if (pinch != 0 || (mod && wheel.y != 0)) {   // pinch, or Cmd + wheel: zoom around the pointer
            zoom_at(d, area, mouse, d->zoom * (pinch != 0 ? 1.0f + pinch : 1.0f + wheel.y * 0.002f));
            max_scroll = fmaxf(0, d->total_h - area.height);
        } else if (wheel.x != 0 || wheel.y != 0) {
            float dy = -wheel.y;
            d->elastic = inp_scroll_precise();
            d->animating = false;
            if (d->elastic) {
                // past an end, resist more the further it goes (like NSScrollView)
                float over = d->scroll < 0 ? -d->scroll : d->scroll - max_scroll;
                if (over > 0 && (d->scroll < 0) == (dy < 0)) dy *= 0.5f / (1 + over / 60);
            }
            d->scroll += dy;
            d->scroll_x -= wheel.x;
        }
    }
    if (input && !ui_text_focused()) {
        bool mod = inp_mod();
        float from = d->animating ? d->scroll_goal : d->scroll, to = from;
        if (inp_key_pressed(KEY_PAGE_DOWN) || inp_key_pressed(KEY_SPACE)) to += area.height * 0.9f;
        if (inp_key_pressed(KEY_PAGE_UP)) to -= area.height * 0.9f;
        if (inp_key_pressed(KEY_DOWN) || inp_key_repeat(KEY_DOWN)) to += 60;
        if (inp_key_pressed(KEY_UP) || inp_key_repeat(KEY_UP)) to -= 60;
        if (inp_key_pressed(KEY_HOME)) to = 0;
        if (inp_key_pressed(KEY_END)) to = max_scroll;
        if (to != from) {
            d->animating = true;
            d->elastic = false;
            d->scroll_goal = clampf(to, 0, max_scroll);
        }
        if (inp_key_pressed(KEY_RIGHT) && !mod) d->pending_page = d->current + 1 < d->npages ? d->current + 1 : d->current;
        if (inp_key_pressed(KEY_LEFT) && !mod) d->pending_page = d->current > 0 ? d->current - 1 : 0;
        if (inp_key_pressed(KEY_EQUAL) || inp_key_pressed(KEY_KP_ADD)) pdf_zoom_by(d, 1.15f);
        if (inp_key_pressed(KEY_MINUS) || inp_key_pressed(KEY_KP_SUBTRACT)) pdf_zoom_by(d, 1 / 1.15f);
        if (inp_key_pressed(KEY_ZERO)) pdf_fit_width(d);
        layout(d);
        max_scroll = fmaxf(0, d->total_h - area.height);
    }

    float dt = GetFrameTime();
    if (d->animating) {
        d->scroll += (d->scroll_goal - d->scroll) * (1 - expf(-dt * 16));
        if (fabsf(d->scroll_goal - d->scroll) < 0.5f) {
            d->scroll = d->scroll_goal;
            d->animating = false;
        }
    }
    if (d->elastic) {
        float limit = area.height * 0.3f;
        d->scroll = clampf(d->scroll, -limit, max_scroll + limit);
        if (!inp_scroll_active()) {   // released: spring back to the edge
            float k = expf(-dt * 14);
            if (d->scroll < 0) d->scroll = d->scroll * k > -0.5f ? 0 : d->scroll * k;
            else if (d->scroll > max_scroll) d->scroll = max_scroll + ((d->scroll - max_scroll) * k < 0.5f ? 0 : (d->scroll - max_scroll) * k);
        }
        if (d->scroll >= 0 && d->scroll <= max_scroll) d->elastic = false;
    }
    if (!d->elastic) d->scroll = clampf(d->scroll, 0, max_scroll);
    float content_w = d->max_w * d->zoom + 2 * PAGE_PAD;
    float max_scroll_x = fmaxf(0, content_w - area.width);
    d->scroll_x = clampf(d->scroll_x, 0, max_scroll_x);
    float x_base = area.x + (content_w < area.width ? (area.width - content_w) / 2 : -d->scroll_x);

    /* ---- draw pages */
    BeginScissorMode((int)area.x, (int)area.y, (int)area.width, (int)area.height);
    DrawRectangleRec(area, T.page_bg);

    float want = d->zoom * dpi;
    bool zoom_stable = GetTime() - d->zoom_changed > RERENDER_DELAY;
    collect_rendered(d, want);
    int first = -1, last = -1;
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

    /* ---- ask the renderer for what is visible, then one page beyond each edge */
    if (first >= 0) {
        int wanted[MAX_REQ], n = 0;
        for (int i = first; i <= last && n < MAX_REQ - 2; i++) wanted[n++] = i;
        wanted[n++] = last + 1;
        wanted[n++] = first - 1;
        int vis_n = last - first + 1;
        d->busy = request_pages(d, wanted, vis_n < MAX_REQ - 2 ? vis_n : MAX_REQ - 2, want, zoom_stable);
        if (!d->busy) request_pages(d, wanted, n, want, zoom_stable);   // prefetch once the view is complete
    }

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
        float ty = track.y + (track.height - th) * clampf(d->scroll / max_scroll, 0, 1);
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
