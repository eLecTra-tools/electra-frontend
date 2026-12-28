// pdfview.c - Continuous-scroll PDF viewer widget backed by MuPDF
//
// Rendering works like Preview: every page has a low-resolution base image that appears almost
// at once, and the visible part of the page is drawn on top as tiles at the exact screen
// resolution. Tiles are rasterized in parallel by a few worker threads from a per-page display
// list, so memory follows the window size rather than the zoom level, and after a zoom only the
// visible tiles are redrawn (the old ones stay on screen, scaled, until the new ones arrive).
//
// Text can be selected as in Preview: drag over the pages (double-click: words, triple: lines),
// Cmd+C copies, Cmd+A selects everything, Esc clears. The worker that builds a page's display
// list also extracts its text (MuPDF's structured text), which lives as long as the display list.
//
// Searching (pdf_find) goes through the pages a few at a time, within a few milliseconds a frame,
// so a long document never holds up drawing; matches are highlighted as they are found.
#include "pdfview.h"
#include "input.h"
#include "platform.h"
#include "ui.h"

#include <mupdf/fitz.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>

#define PAGE_GAP 14.0f
#define PAGE_PAD 20.0f
#define MIN_ZOOM 0.2f
#define MAX_ZOOM 6.0f
#define TILE 512                 // tile side in device pixels
#define BASE_SIDE 1024.0f        // longest side of the low-resolution base image, in pixels
#define NWORKERS 4               // rasterizer threads per document
#define MAX_JOBS 128
#define KEEP_AROUND 2            // pages beyond the visible ones that keep their base image
#define KEEP_DLIST 4             // ...and their display list
#define RERENDER_DELAY 0.06      // seconds a zoom must be stable before re-rasterizing tiles
#define MAX_VISIBLE_LINKS 256

typedef struct {
    float x0, y0, x1, y1;    // relative to the page's top-left corner, in points
    char *uri;
    int target_page;         // internal destination, or -1 for external links
} Link;

// tx < 0: the page's base image; otherwise tile (tx, ty) of the page rasterized at `scale`
typedef struct {
    int page, tx, ty;
    float scale;
} Job;

// A match of the search: its quads (one per line it spans) in the document's quad list
typedef struct {
    int page, q0, nq;
} FindHit;

// A finished job waiting for the main thread to upload it
typedef struct Rendered {
    struct Rendered *next;
    Job job;
    int x0, y0, w, h;        // pixel rectangle inside the page at job.scale
    unsigned char *rgba;     // NULL if rendering failed
    Link *links;             // set by the job that first loaded the page
    int nlinks;
    bool has_links;
    fz_stext_page *text;     // set by the job that built the page's display list
    bool has_text;
} Rendered;

typedef struct {
    int page, tx, ty;
    float scale;
    int x0, y0, w, h;        // pixels inside the page at `scale`
    Texture2D tex;
    unsigned used;           // frame it was last drawn or wanted
} Tile;

// Main thread only, except the bounds, which are fixed after pdf_open
typedef struct PdfDoc PdfDoc;

typedef struct {
    PdfDoc *d;
    int index;
} WorkerArg;

typedef struct {
    float ox, oy, w, h;      // page bounds in points
    Texture2D base;
    float base_scale;
    bool links_loaded, failed;
    Link *links;
    int nlinks;
    fz_stext_page *text;     // its text, while its display list is kept (NULL: none or not yet)
    bool text_loaded;
} Page;

typedef struct { long long inode, size, mtime; } FileId;   // which version of a file

struct PdfDoc {
    char path[2048];
    FileId file;             // the one that was read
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
    bool has_place;          // place: to go to when next shown
    PdfPlace place;
    int current;
    double zoom_changed;
    Rectangle view_area;     // where the document was drawn last frame (anchors toolbar/key zoom)
    bool dragging_bar;
    float drag_off;
    PdfLinkInfo vis[MAX_VISIBLE_LINKS];
    int nvis;
    bool busy;

    // text selection: from the anchor (where the press was) to the focus, in page coordinates
    bool sel;                // something is selected
    bool selecting;          // the button is down after a press on the pages
    bool sel_dragged;        // ...and moved: not a click (a link under it is not followed)
    int sel_mode;            // FZ_SELECT_CHARS, _WORDS (double click), _LINES (triple click)
    int sel_pa, sel_pb;
    fz_point sel_a, sel_b;
    Vector2 press_at;
    double click_t;          // the last press, for double and triple clicks
    int clicks;

    // search (main thread): the matches of find_q found so far, in page order
    char find_q[256];
    int find_page;           // the next page to search (npages: all of them are)
    int find_from;           // the page shown when the search began: its first match becomes current
    FindHit *hits;
    int nhits, cap_hits;
    fz_quad *hq;
    int nhq, cap_hq;
    int find_cur;            // the current match, -1 none
    bool find_show;          // scroll it into view

    Tile *tiles;             // main thread
    int ntiles, cap_tiles;
    bool cache_empty;        // released while hidden: nothing to free until drawn again
    unsigned frame;

    // Workers. Only they touch `doc` after pdf_open, each through its own cloned context.
    pthread_t threads[NWORKERS];
    WorkerArg args[NWORKERS];
    fz_context *wctx[NWORKERS];
    int nthreads;
    pthread_mutex_t doc_lock;     // one worker at a time loads pages and builds display lists
    fz_display_list **dlist;      // per page, protected by doc_lock
    bool *links_sent;             // protected by doc_lock
    pthread_mutex_t lock;
    pthread_cond_t wake;
    // ---- protected by lock
    bool quit;
    Job queue[MAX_JOBS];          // most urgent first
    int nqueue;
    Job working[NWORKERS];
    bool is_working[NWORKERS];
    Rendered *done;
};

static void *worker_main(void *arg);

static fz_context *ctx;   // main thread; workers use clones of it
static pthread_mutex_t fz_mutex[FZ_LOCK_MAX];

static void fz_lock_cb(void *user, int lock) { pthread_mutex_lock(&fz_mutex[lock]); }
static void fz_unlock_cb(void *user, int lock) { pthread_mutex_unlock(&fz_mutex[lock]); }

bool pdf_init(void) {
    for (int i = 0; i < FZ_LOCK_MAX; i++) pthread_mutex_init(&fz_mutex[i], NULL);
    fz_locks_context locks = { NULL, fz_lock_cb, fz_unlock_cb };
    // decoded images and fonts shared by all documents
    ctx = fz_new_context(NULL, &locks, 96 << 20);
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

static float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

static bool job_eq(Job a, Job b) {
    return a.page == b.page && a.tx == b.tx && a.ty == b.ty && fabsf(a.scale - b.scale) < 0.001f;
}

static float base_scale(const Page *pg) { return BASE_SIDE / fmaxf(pg->w, pg->h); }

static bool file_id(const char *path, FileId *id) {
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return false;
    *id = (FileId){ (long long)st.st_ino, (long long)st.st_size, (long long)st.st_mtime };
    return true;
}

// A deleted file is no news (its pages stay readable), and one written this very second may not be whole yet
bool pdf_outdated(PdfDoc *d) {
    FileId now;
    if (!file_id(d->path, &now) || time(NULL) - now.mtime < 1) return false;
    return now.inode != d->file.inode || now.size != d->file.size || now.mtime != d->file.mtime;
}

PdfDoc *pdf_reload(PdfDoc *d) {
    char path[sizeof(d->path)], err[256];
    snprintf(path, sizeof(path), "%s", d->path);
    PdfDoc *fresh = pdf_open(path, err, sizeof(err));
    if (!fresh) {
        file_id(path, &d->file);   // not read again until it changes
        return NULL;
    }
    PdfPlace at = pdf_place(d);
    if (at.page >= fresh->npages) at = (PdfPlace){ at.fit, at.zoom, fresh->npages - 1, 0, 0 };
    pdf_set_place(fresh, at);
    pdf_close(d);
    return fresh;
}

PdfDoc *pdf_open(const char *path, char *err, int errlen) {
    FileId file = { 0 };
    file_id(path, &file);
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
    d->file = file;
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
    d->find_cur = -1;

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

    d->dlist = calloc(n, sizeof(fz_display_list *));
    d->links_sent = calloc(n, sizeof(bool));
    pthread_mutex_init(&d->doc_lock, NULL);
    pthread_mutex_init(&d->lock, NULL);
    pthread_cond_init(&d->wake, NULL);

    for (int i = 0; i < NWORKERS; i++) {
        d->wctx[i] = fz_clone_context(ctx);
        d->args[i] = (WorkerArg){ d, i };
        if (!d->wctx[i] || pthread_create(&d->threads[i], NULL, worker_main, &d->args[i]) != 0) break;
        d->nthreads++;
    }
    if (d->nthreads == 0) {
        snprintf(err, errlen, "cannot start the page renderer");
        pdf_close(d);
        return NULL;
    }
    return d;
}

static void free_links(Link *links, int n) {
    for (int i = 0; i < n; i++) free(links[i].uri);
    free(links);
}


static void free_rendered(Rendered *r) {
    while (r) {
        Rendered *next = r->next;
        if (r->text) fz_drop_stext_page(ctx, r->text);
        free(r->rgba);
        free_links(r->links, r->nlinks);
        free(r);
        r = next;
    }
}

void pdf_close(PdfDoc *d) {
    if (!d) return;
    pthread_mutex_lock(&d->lock);
    d->quit = true;
    pthread_cond_broadcast(&d->wake);
    pthread_mutex_unlock(&d->lock);
    for (int i = 0; i < d->nthreads; i++) pthread_join(d->threads[i], NULL);
    for (int i = 0; i < d->npages; i++) {
        if (d->dlist[i]) fz_drop_display_list(ctx, d->dlist[i]);
    }
    for (int i = 0; i < NWORKERS; i++) {
        if (d->wctx[i]) fz_drop_context(d->wctx[i]);
    }
    free_rendered(d->done);
    free(d->dlist);
    free(d->links_sent);
    pthread_mutex_destroy(&d->doc_lock);
    pthread_mutex_destroy(&d->lock);
    pthread_cond_destroy(&d->wake);
    for (int i = 0; i < d->ntiles; i++) UnloadTexture(d->tiles[i].tex);
    free(d->tiles);
    for (int i = 0; i < d->npages; i++) {
        if (d->pages[i].base.id) UnloadTexture(d->pages[i].base);
        free_links(d->pages[i].links, d->pages[i].nlinks);
        if (d->pages[i].text) fz_drop_stext_page(ctx, d->pages[i].text);
    }
    free(d->hits);
    free(d->hq);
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

PdfPlace pdf_place(const PdfDoc *d) {
    if (d->has_place) return d->place;   // not shown since
    if (d->total_h <= 0) return (PdfPlace){ d->fit, d->zoom, d->pending_page > 0 ? d->pending_page : 0, 0, 0 };
    int i = 0;
    while (i + 1 < d->npages && d->offs[i + 1] <= d->scroll) i++;
    return (PdfPlace){ d->fit, d->zoom, i, (d->scroll - d->offs[i]) / d->zoom, d->scroll_x / d->zoom };
}

void pdf_set_place(PdfDoc *d, PdfPlace p) {
    if (p.page < 0 || p.page >= d->npages || !isfinite(p.y) || !isfinite(p.x)) p.page = 0, p.y = p.x = 0;
    if (!(p.zoom >= MIN_ZOOM && p.zoom <= MAX_ZOOM)) p.fit = true;
    d->place = p;
    d->has_place = true;
    d->fit = p.fit;
    if (!p.fit) d->zoom = p.zoom;
}

int pdf_visible_links(const PdfDoc *d, PdfLinkInfo *out, int max) {
    int n = d->nvis < max ? d->nvis : max;
    memcpy(out, d->vis, sizeof(PdfLinkInfo) * n);
    return n;
}

size_t pdf_texture_bytes(const PdfDoc *d) {
    size_t n = 0;
    for (int i = 0; i < d->npages; i++) n += (size_t)d->pages[i].base.width * d->pages[i].base.height * 4;
    for (int i = 0; i < d->ntiles; i++) n += (size_t)d->tiles[i].w * d->tiles[i].h * 4;
    return n;
}

void pdf_release(PdfDoc *d) {
    if (!d->ntiles && d->cache_empty) return;
    for (int i = 0; i < d->ntiles; i++) UnloadTexture(d->tiles[i].tex);
    d->ntiles = 0;
    for (int i = 0; i < d->npages; i++) {
        if (d->pages[i].base.id) UnloadTexture(d->pages[i].base);
        d->pages[i].base = (Texture2D){ 0 };
    }
    pthread_mutex_lock(&d->lock);
    d->nqueue = 0;
    pthread_mutex_unlock(&d->lock);
    d->cache_empty = true;
}

bool pdf_busy(const PdfDoc *d) {
    return d->busy || d->animating || d->elastic || GetTime() - d->zoom_changed < RERENDER_DELAY + 0.03;
}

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

/* ---------------------------------------------------------------- workers */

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

// The page's display list (built on first use), with a reference for the caller
static fz_display_list *get_dlist(PdfDoc *d, fz_context *c, int i, Rendered *r) {
    fz_display_list *volatile dl = NULL;
    pthread_mutex_lock(&d->doc_lock);
    if (!d->dlist[i]) {
        fz_page *volatile page = NULL;
        fz_try(c) {
            page = fz_load_page(c, d->doc, i);
            d->dlist[i] = fz_new_display_list_from_page(c, page);
            if (!d->links_sent[i]) {
                load_links(d, c, i, page, r);
                d->links_sent[i] = true;
            }
            r->has_text = true;   // NULL if it cannot be read: the page is drawn all the same
            fz_try(c) r->text = fz_new_stext_page_from_display_list(c, d->dlist[i], NULL);
            fz_catch(c) r->text = NULL;
        }
        fz_always(c) fz_drop_page(c, page);
        fz_catch(c) { /* d->dlist[i] stays NULL: the page failed */ }
    }
    if (d->dlist[i]) dl = fz_keep_display_list(c, d->dlist[i]);
    pthread_mutex_unlock(&d->doc_lock);
    return dl;
}

static Rendered *run_job(PdfDoc *d, fz_context *c, Job job) {
    const Page *pg = &d->pages[job.page];
    Rendered *r = calloc(1, sizeof(*r));
    r->job = job;
    fz_display_list *dl = get_dlist(d, c, job.page, r);
    if (!dl) return r;

    // page space -> pixels with the page's top-left corner at (0, 0)
    fz_matrix m = fz_concat(fz_translate(-pg->ox, -pg->oy), fz_scale(job.scale, job.scale));
    fz_irect page_px = fz_round_rect(fz_transform_rect(fz_make_rect(pg->ox, pg->oy, pg->ox + pg->w, pg->oy + pg->h), m));
    fz_irect box = page_px;
    if (job.tx >= 0) {
        fz_irect tile = { job.tx * TILE, job.ty * TILE, (job.tx + 1) * TILE, (job.ty + 1) * TILE };
        box = fz_intersect_irect(page_px, tile);
    }

    fz_pixmap *volatile pix = NULL;
    fz_device *volatile dev = NULL;
    fz_try(c) {
        pix = fz_new_pixmap_with_bbox(c, fz_device_rgb(c), box, NULL, 1);
        fz_clear_pixmap_with_value(c, pix, 255);   // white and opaque
        dev = fz_new_draw_device(c, fz_identity, pix);
        fz_run_display_list(c, dl, dev, m, fz_rect_from_irect(box), NULL);
        fz_close_device(c, dev);
    }
    fz_always(c) {
        fz_drop_device(c, dev);
        fz_drop_display_list(c, dl);
    }
    fz_catch(c) {
        if (pix) fz_drop_pixmap(c, pix);
        return r;   // rgba == NULL: failed
    }

    r->x0 = box.x0;
    r->y0 = box.y0;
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

static void *worker_main(void *arg) {
    PdfDoc *d = ((WorkerArg *)arg)->d;
    int me = ((WorkerArg *)arg)->index;
    for (;;) {
        pthread_mutex_lock(&d->lock);
        while (!d->quit && d->nqueue == 0) pthread_cond_wait(&d->wake, &d->lock);
        if (d->quit) {
            pthread_mutex_unlock(&d->lock);
            break;
        }
        Job job = d->queue[0];
        memmove(d->queue, d->queue + 1, sizeof(Job) * --d->nqueue);
        d->working[me] = job;
        d->is_working[me] = true;
        pthread_mutex_unlock(&d->lock);

        Rendered *r = run_job(d, d->wctx[me], job);

        pthread_mutex_lock(&d->lock);
        r->next = d->done;
        d->done = r;
        d->is_working[me] = false;
        pthread_mutex_unlock(&d->lock);
    }
    return NULL;
}

/* ---------------------------------------------------------------- tile cache (main thread) */

static Tile *find_tile(PdfDoc *d, int page, int tx, int ty, float scale) {
    for (int i = 0; i < d->ntiles; i++) {
        Tile *t = &d->tiles[i];
        if (t->page == page && t->tx == tx && t->ty == ty && fabsf(t->scale - scale) < 0.001f) return t;
    }
    return NULL;
}

static void drop_tile(PdfDoc *d, int i) {
    UnloadTexture(d->tiles[i].tex);
    d->tiles[i] = d->tiles[--d->ntiles];
}

static Texture2D upload(const Rendered *r) {
    Image img = { .data = r->rgba, .width = r->w, .height = r->h, .mipmaps = 1,
                  .format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8 };
    Texture2D t = LoadTextureFromImage(img);
    SetTextureFilter(t, TEXTURE_FILTER_BILINEAR);
    return t;
}

// Uploads what the workers finished
static void collect_rendered(PdfDoc *d) {
    pthread_mutex_lock(&d->lock);
    Rendered *list = d->done;
    d->done = NULL;
    pthread_mutex_unlock(&d->lock);
    for (Rendered *r = list; r; r = r->next) {
        Page *pg = &d->pages[r->job.page];
        if (r->has_links && !pg->links_loaded) {
            pg->links = r->links;
            pg->nlinks = r->nlinks;
            pg->links_loaded = true;
            r->links = NULL;
            r->nlinks = 0;
        }
        if (r->has_text && !pg->text_loaded) {
            pg->text = r->text;
            pg->text_loaded = true;
            r->text = NULL;
        }
        if (!r->rgba) {
            pg->failed = true;
            continue;
        }
        if (r->job.tx < 0) {
            if (pg->base.id) UnloadTexture(pg->base);
            pg->base = upload(r);
            pg->base_scale = r->job.scale;
            continue;
        }
        if (find_tile(d, r->job.page, r->job.tx, r->job.ty, r->job.scale)) continue;
        if (d->ntiles == d->cap_tiles) {
            d->cap_tiles = d->cap_tiles ? d->cap_tiles * 2 : 64;
            d->tiles = realloc(d->tiles, sizeof(Tile) * d->cap_tiles);
        }
        d->tiles[d->ntiles++] = (Tile){ r->job.page, r->job.tx, r->job.ty, r->job.scale,
                                        r->x0, r->y0, r->w, r->h, upload(r), d->frame };
    }
    free_rendered(list);
}

// Is the job already done, queued or being worked on? (lock held)
static bool job_pending(PdfDoc *d, Job j) {
    for (int i = 0; i < d->nthreads; i++) if (d->is_working[i] && job_eq(d->working[i], j)) return true;
    for (Rendered *r = d->done; r; r = r->next) if (job_eq(r->job, j)) return true;
    return false;
}

static void layout(PdfDoc *d) {
    float y = PAGE_PAD;
    for (int i = 0; i < d->npages; i++) {
        d->offs[i] = y;
        y += d->pages[i].h * d->zoom + PAGE_GAP;
    }
    d->total_h = y - PAGE_GAP + PAGE_PAD;
}

// Draws a texture holding pixels (x0, y0, w, h) of the page rasterized at `scale`
static void draw_part(Texture2D tex, Rectangle pr, float zoom, float scale, int x0, int y0, int w, int h) {
    float k = zoom / scale;   // view units per pixel
    Rectangle dst = { pr.x + x0 * k, pr.y + y0 * k, w * k, h * k };
    DrawTexturePro(tex, (Rectangle){ 0, 0, (float)w, (float)h }, dst, (Vector2){ 0, 0 }, 0, WHITE);
}

// Where page i is drawn: on whole device pixels, so tiles at full resolution map 1:1 to the screen
static Rectangle page_rect(const PdfDoc *d, int i, Rectangle area, float x_base, float dpi) {
    const Page *pg = &d->pages[i];
    float pw = pg->w * d->zoom, ph = pg->h * d->zoom, top = area.y + d->offs[i] - d->scroll;
    return (Rectangle){ roundf((x_base + PAGE_PAD + (d->max_w * d->zoom - pw) / 2) * dpi) / dpi, roundf(top * dpi) / dpi, pw, ph };
}

/* ---------------------------------------------------------------- text selection */

// The page under a screen point (or the nearest one), and the point on it in page coordinates
static int page_at(const PdfDoc *d, Rectangle area, float x_base, float dpi, Vector2 p, fz_point *out, bool *inside) {
    float y = d->scroll + (p.y - area.y);
    int i = 0;
    while (i + 1 < d->npages && d->offs[i + 1] - PAGE_GAP / 2 <= y) i++;
    const Page *pg = &d->pages[i];
    Rectangle pr = page_rect(d, i, area, x_base, dpi);
    if (inside) *inside = CheckCollisionPointRec(p, pr);
    *out = fz_make_point(pg->ox + clampf((p.x - pr.x) / d->zoom, 0, pg->w), pg->oy + clampf((p.y - pr.y) / d->zoom, 0, pg->h));
    return i;
}

typedef struct { int p0, p1; fz_point a, b; } SelRange;

// The selection in reading order: first page and point, last page and point
static SelRange sel_range(const PdfDoc *d) {
    SelRange r = { d->sel_pa, d->sel_pb, d->sel_a, d->sel_b };
    bool same_line = fabsf(r.b.y - r.a.y) <= 2;
    if (r.p1 < r.p0 || (r.p1 == r.p0 && (same_line ? r.b.x < r.a.x : r.b.y < r.a.y))) {
        r = (SelRange){ d->sel_pb, d->sel_pa, d->sel_b, d->sel_a };
    }
    return r;
}

// The ends of the selection on page i (pages in between are whole), snapped to words or lines
static void sel_ends(const PdfDoc *d, SelRange r, int i, fz_stext_page *text, fz_point *a, fz_point *b) {
    const Page *pg = &d->pages[i];
    *a = i == r.p0 ? r.a : fz_make_point(pg->ox, pg->oy);
    *b = i == r.p1 ? r.b : fz_make_point(pg->ox + pg->w, pg->oy + pg->h);
    if (d->sel_mode == FZ_SELECT_CHARS || !text) return;
    fz_try(ctx) {
        if (i == r.p0 && i == r.p1) {
            fz_snap_selection(ctx, text, a, b, d->sel_mode);
        } else if (i == r.p0) {
            fz_point e = *a;
            fz_snap_selection(ctx, text, a, &e, d->sel_mode);
        } else if (i == r.p1) {
            fz_point s = *b;
            fz_snap_selection(ctx, text, &s, b, d->sel_mode);
        }
    }
    fz_catch(ctx) { /* unsnapped */ }
}

static void draw_selection(const PdfDoc *d, int i, Rectangle pr) {
    if (!d->sel) return;
    SelRange r = sel_range(d);
    const Page *pg = &d->pages[i];
    if (i < r.p0 || i > r.p1 || !pg->text) return;
    fz_point a, b;
    sel_ends(d, r, i, pg->text, &a, &b);
    static fz_quad quads[2048];
    int n = 0;
    fz_try(ctx) n = fz_highlight_selection(ctx, pg->text, a, b, quads, 2048);
    fz_catch(ctx) n = 0;
    Color c = { T.accent.r, T.accent.g, T.accent.b, 85 };
    for (int k = 0; k < n; k++) {
        fz_rect q = fz_rect_from_quad(quads[k]);
        DrawRectangleRec((Rectangle){ pr.x + (q.x0 - pg->ox) * d->zoom, pr.y + (q.y0 - pg->oy) * d->zoom,
                                      (q.x1 - q.x0) * d->zoom, (q.y1 - q.y0) * d->zoom }, c);
    }
}

// Is p (page coordinates) on a line of text?
static bool over_text(const Page *pg, fz_point p) {
    if (!pg->text) return false;
    for (fz_stext_block *b = pg->text->first_block; b; b = b->next) {
        if (b->type != FZ_STEXT_BLOCK_TEXT || !fz_is_point_inside_rect(p, b->bbox)) continue;
        for (fz_stext_line *l = b->u.t.first_line; l; l = l->next)
            if (fz_is_point_inside_rect(p, l->bbox)) return true;
    }
    return false;
}

// A page's text now: kept, or read for the moment (*temp: the caller drops it)
static fz_stext_page *text_now(PdfDoc *d, int i, bool *temp) {
    *temp = false;
    if (d->pages[i].text) return d->pages[i].text;
    if (d->pages[i].failed) return NULL;
    fz_stext_page *volatile t = NULL;
    fz_page *volatile page = NULL;
    pthread_mutex_lock(&d->doc_lock);   // the workers use the document under this lock
    fz_try(ctx) {
        if (d->dlist[i]) t = fz_new_stext_page_from_display_list(ctx, d->dlist[i], NULL);
        else {
            page = fz_load_page(ctx, d->doc, i);
            t = fz_new_stext_page_from_page(ctx, page, NULL);
        }
    }
    fz_always(ctx) fz_drop_page(ctx, page);
    fz_catch(ctx) t = NULL;
    pthread_mutex_unlock(&d->doc_lock);
    *temp = t != NULL;
    return t;
}

bool pdf_has_selection(const PdfDoc *d) { return d->sel; }

void pdf_clear_selection(PdfDoc *d) {
    d->sel = d->selecting = false;
}

void pdf_select_all(PdfDoc *d) {
    const Page *last = &d->pages[d->npages - 1];
    d->sel = true;
    d->selecting = false;
    d->sel_mode = FZ_SELECT_CHARS;
    d->sel_pa = 0;
    d->sel_a = fz_make_point(d->pages[0].ox, d->pages[0].oy);
    d->sel_pb = d->npages - 1;
    d->sel_b = fz_make_point(last->ox + last->w, last->oy + last->h);
}

char *pdf_selection_text(PdfDoc *d) {
    if (!d->sel) return NULL;
    SelRange r = sel_range(d);
    size_t len = 0, cap = 4096;
    char *out = malloc(cap);
    if (!out) return NULL;
    out[0] = '\0';
    for (int i = r.p0; i <= r.p1; i++) {
        bool temp;
        fz_stext_page *text = text_now(d, i, &temp);
        if (!text) continue;
        fz_point a, b;
        sel_ends(d, r, i, text, &a, &b);
        char *volatile s = NULL;
        fz_try(ctx) s = fz_copy_selection(ctx, text, a, b, 0);
        fz_catch(ctx) s = NULL;
        if (temp) fz_drop_stext_page(ctx, text);
        if (!s) continue;
        size_t n = strlen(s);
        while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == ' ')) n--;   // pages end with a line break
        if (n && len + n + 2 > cap) {
            while (len + n + 2 > cap) cap *= 2;
            char *grown = realloc(out, cap);
            if (!grown) {
                fz_free(ctx, s);
                break;
            }
            out = grown;
        }
        if (n) {
            if (len) out[len++] = '\n';
            memcpy(out + len, s, n);
            len += n;
            out[len] = '\0';
        }
        fz_free(ctx, s);
    }
    return out;
}

// Presses and drags on the pages select text
static void select_input(PdfDoc *d, Rectangle area, float x_base, float dpi, bool hover, bool on_bar, float max_scroll) {
    Vector2 mouse = inp_mouse();
    if (hover && !on_bar && inp_pressed(MOUSE_BUTTON_LEFT)) {
        double now = GetTime();
        bool near = fabsf(mouse.x - d->press_at.x) < 5 && fabsf(mouse.y - d->press_at.y) < 5;
        d->clicks = near && now - d->click_t < plat_double_click_interval() ? d->clicks + 1 : 1;
        d->click_t = now;
        d->press_at = mouse;
        fz_point p;
        bool inside;
        int i = page_at(d, area, x_base, dpi, mouse, &p, &inside);
        d->sel = false;
        d->sel_dragged = false;
        if (inside) {
            d->selecting = true;
            d->sel_mode = d->clicks >= 3 ? FZ_SELECT_LINES : d->clicks == 2 ? FZ_SELECT_WORDS : FZ_SELECT_CHARS;
            d->sel = d->sel_mode != FZ_SELECT_CHARS;   // a word or a line at once
            d->sel_pa = d->sel_pb = i;
            d->sel_a = d->sel_b = p;
        }
    }
    if (!d->selecting) return;
    if (!inp_down(MOUSE_BUTTON_LEFT)) {
        d->selecting = false;
        return;
    }
    if (fabsf(mouse.x - d->press_at.x) > 3 || fabsf(mouse.y - d->press_at.y) > 3) {
        d->sel_dragged = true;
        d->sel = true;
    }
    // past the top or bottom edge: the pages scroll under the pointer
    float over = mouse.y < area.y ? mouse.y - area.y : mouse.y > area.y + area.height ? mouse.y - (area.y + area.height) : 0;
    if (over != 0) {
        d->scroll = clampf(d->scroll + over * GetFrameTime() * 12, 0, max_scroll);
        d->animating = d->elastic = false;
    }
    Vector2 m = { mouse.x, clampf(mouse.y, area.y, area.y + area.height) };
    d->sel_pb = page_at(d, area, x_base, dpi, m, &d->sel_b, NULL);
}

/* ---------------------------------------------------------------- search */

static void find_add(PdfDoc *d, int page, const fz_quad *q, int n) {
    if (d->nhits == d->cap_hits) {
        int cap = d->cap_hits ? d->cap_hits * 2 : 64;
        FindHit *grown = realloc(d->hits, sizeof(FindHit) * cap);
        if (!grown) return;
        d->hits = grown;
        d->cap_hits = cap;
    }
    if (d->nhq + n > d->cap_hq) {
        int cap = d->cap_hq ? d->cap_hq * 2 : 128;
        while (cap < d->nhq + n) cap *= 2;
        fz_quad *grown = realloc(d->hq, sizeof(fz_quad) * cap);
        if (!grown) return;
        d->hq = grown;
        d->cap_hq = cap;
    }
    memcpy(d->hq + d->nhq, q, sizeof(fz_quad) * n);
    d->hits[d->nhits] = (FindHit){ page, d->nhq, n };
    d->nhq += n;
    // the first match from the page that was shown is the one to go to
    if (d->find_cur < 0 && page >= d->find_from) {
        d->find_cur = d->nhits;
        d->find_show = true;
    }
    d->nhits++;
}

// Searches the next pages, for about `budget` seconds (at least one page)
static void find_work(PdfDoc *d, double budget) {
    if (!d->find_q[0] || d->find_page >= d->npages) return;
    static fz_quad quads[512];
    static int marks[512];
    double until = GetTime() + budget;
    do {
        int i = d->find_page++;
        bool temp;
        fz_stext_page *text = text_now(d, i, &temp);
        if (!text) continue;
        int n = 0;
        fz_try(ctx) n = fz_search_stext_page(ctx, text, d->find_q, marks, quads, 512);
        fz_catch(ctx) n = 0;
        if (temp) fz_drop_stext_page(ctx, text);
        for (int k = 0; k < n;) {   // a match starts at each mark and spans the quads up to the next
            int e = k + 1;
            while (e < n && !marks[e]) e++;
            find_add(d, i, quads + k, e - k);
            k = e;
        }
    } while (d->find_page < d->npages && GetTime() < until);
    if (d->find_page >= d->npages && d->find_cur < 0 && d->nhits) {   // none after it: from the top
        d->find_cur = 0;
        d->find_show = true;
    }
}

void pdf_find(PdfDoc *d, const char *query) {
    if (!strcmp(query, d->find_q)) return;
    snprintf(d->find_q, sizeof(d->find_q), "%s", query);
    d->nhits = d->nhq = 0;
    d->find_cur = -1;
    d->find_page = 0;
    d->find_from = d->current;
    d->find_show = false;
}

void pdf_find_step(PdfDoc *d, int dir) {
    if (!d->nhits) return;
    d->find_cur = d->find_cur < 0 ? (dir > 0 ? 0 : d->nhits - 1) : (d->find_cur + dir + d->nhits) % d->nhits;
    d->find_show = true;
}

void pdf_find_status(const PdfDoc *d, int *current, int *count, bool *done) {
    *current = d->find_cur + 1;
    *count = d->nhits;
    *done = !d->find_q[0] || d->find_page >= d->npages;
}

// The matches on page i: all of them tinted, the current one stronger and outlined
static void draw_hits(const PdfDoc *d, int i, Rectangle pr) {
    const Page *pg = &d->pages[i];
    for (int h = 0; h < d->nhits; h++) {
        if (d->hits[h].page != i) continue;
        bool cur = h == d->find_cur;
        for (int k = 0; k < d->hits[h].nq; k++) {
            fz_rect q = fz_rect_from_quad(d->hq[d->hits[h].q0 + k]);
            Rectangle r = { pr.x + (q.x0 - pg->ox) * d->zoom - 1, pr.y + (q.y0 - pg->oy) * d->zoom - 1, (q.x1 - q.x0) * d->zoom + 2,
                            (q.y1 - q.y0) * d->zoom + 2 };
            DrawRectangleRec(r, cur ? (Color){ 255, 150, 0, 140 } : (Color){ 255, 214, 0, 90 });
            if (cur) DrawRectangleLinesEx(r, 1.5f, (Color){ 230, 110, 0, 255 });
        }
    }
}

// Scrolls so that the current match is in view (a third of the way down), unless it already is
static void find_scroll(PdfDoc *d, Rectangle area, float max_scroll) {
    if (!d->find_show || d->find_cur < 0) return;
    d->find_show = false;
    const FindHit *h = &d->hits[d->find_cur];
    const Page *pg = &d->pages[h->page];
    fz_rect q = fz_rect_from_quad(d->hq[h->q0]);
    float y = d->offs[h->page] + (q.y0 - pg->oy) * d->zoom, at = y - d->scroll;
    if (at > area.height * 0.1f && at < area.height * 0.85f) return;
    d->scroll_goal = clampf(y - area.height * 0.33f, 0, max_scroll);
    d->animating = true;
    d->elastic = false;
}

PdfViewResult pdf_view(PdfDoc *d, Rectangle area, float dpi, bool input, bool keys) {
    d->view_area = area;
    d->frame++;
    d->cache_empty = false;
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

    if (d->has_place) {
        d->has_place = false;
        d->scroll = d->offs[d->place.page] + d->place.y * d->zoom;   // clamped below
        d->scroll_x = d->place.x * d->zoom;
        d->elastic = d->animating = false;
    }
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
            if (d->elastic) {
                // trackpad: follow the fingers 1:1; past an end, resist more the further it goes
                // (like NSScrollView)
                float over = d->scroll < 0 ? -d->scroll : d->scroll - max_scroll;
                if (over > 0 && (d->scroll < 0) == (dy < 0)) dy *= 0.5f / (1 + over / 60);
                d->animating = false;
                d->scroll += dy;
            } else if (dy != 0) {
                // mouse wheel notches: glide to the new position, as macOS does for line scrolls
                d->scroll_goal = clampf((d->animating ? d->scroll_goal : d->scroll) + dy, 0, max_scroll);
                d->animating = true;
            }
            d->scroll_x -= wheel.x;
        }
    }
    if (input && keys && !ui_text_focused()) {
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
        if (mod && inp_key_pressed(KEY_A)) pdf_select_all(d);
        if (mod && inp_key_pressed(KEY_C) && d->sel) res.copied = pdf_selection_text(d);
        if (inp_key_pressed(KEY_ESCAPE)) pdf_clear_selection(d);
        layout(d);
        max_scroll = fmaxf(0, d->total_h - area.height);
    }

    find_work(d, 0.004);
    find_scroll(d, area, max_scroll);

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
    bool on_bar = max_scroll > 0 && mouse.x >= area.x + area.width - 16;
    if (input) select_input(d, area, x_base, dpi, hover, on_bar, max_scroll);
    else d->selecting = false;

    /* ---- what should be rasterized: base images first (they show up fastest), then the
            visible tiles nearest the center, then a margin of tiles above and below */
    float want = d->zoom * dpi;   // pixels per point on screen
    bool zoom_stable = GetTime() - d->zoom_changed > RERENDER_DELAY;
    collect_rendered(d);

    Job jobs[MAX_JOBS];
    int njobs = 0;
    bool missing = false;   // something visible is not on screen at full resolution yet
    float margin = area.height * 0.5f;
    Rectangle reach = { area.x, area.y - margin, area.width, area.height + 2 * margin };
    int first = -1, last = -1;
    d->current = 0;
    for (int i = 0; i < d->npages; i++) {
        if (d->offs[i] <= d->scroll + area.height * 0.35f) d->current = i;
        float top = area.y + d->offs[i] - d->scroll;
        if (top + d->pages[i].h * d->zoom >= area.y && top <= area.y + area.height) {
            if (first < 0) first = i;
            last = i;
        }
    }

    pthread_mutex_lock(&d->lock);
#define WANT(j, visible)                                                                    \
    do {                                                                                    \
        Job j_ = (j);                                                                       \
        if (visible) missing = true;                                                        \
        if (njobs < MAX_JOBS && !job_pending(d, j_)) jobs[njobs++] = j_;                    \
    } while (0)
    for (int pass = 0; pass < 3 && first >= 0; pass++) {
        // pass 0: base images of visible pages; 1: tiles of visible pages; 2: neighbors' base images
        int from = pass == 2 ? first - KEEP_AROUND : first, to = pass == 2 ? last + KEEP_AROUND : last;
        for (int i = from > 0 ? from : 0; i <= to && i < d->npages; i++) {
            Page *pg = &d->pages[i];
            if (pg->failed) continue;
            if (pass != 1) {
                if (!pg->base.id) WANT(((Job){ i, -1, -1, base_scale(pg) }), pass == 0);
                continue;
            }
            if (want <= pg->base_scale * 1.01f || !pg->base.id) continue;   // base is sharp enough
            if (!zoom_stable) {
                missing = true;
                continue;
            }
            // tiles of this page inside the visible area plus the margin, center-out
            float top = area.y + d->offs[i] - d->scroll;
            Rectangle pr = { x_base + PAGE_PAD + (d->max_w * d->zoom - pg->w * d->zoom) / 2, top, pg->w * d->zoom, pg->h * d->zoom };
            float k = want / d->zoom;   // pixels per view unit
            int ntx = (int)ceilf(pg->w * want / TILE), nty = (int)ceilf(pg->h * want / TILE);
            int tx0 = (int)floorf((reach.x - pr.x) * k / TILE), tx1 = (int)floorf((reach.x + reach.width - pr.x) * k / TILE);
            int ty0 = (int)floorf((reach.y - pr.y) * k / TILE), ty1 = (int)floorf((reach.y + reach.height - pr.y) * k / TILE);
            tx0 = tx0 < 0 ? 0 : tx0;
            ty0 = ty0 < 0 ? 0 : ty0;
            tx1 = tx1 >= ntx ? ntx - 1 : tx1;
            ty1 = ty1 >= nty ? nty - 1 : ty1;
            float cx = (area.x + area.width / 2 - pr.x) * k / TILE, cy = (area.y + area.height / 2 - pr.y) * k / TILE;
            // collect, then order by distance from the center of the view
            Job cand[512];
            float dist[512];
            int nc = 0;
            for (int ty = ty0; ty <= ty1; ty++) {
                for (int tx = tx0; tx <= tx1 && nc < 512; tx++) {
                    Tile *t = find_tile(d, i, tx, ty, want);
                    if (t) {
                        t->used = d->frame;
                        continue;
                    }
                    cand[nc] = (Job){ i, tx, ty, want };
                    dist[nc++] = (tx + 0.5f - cx) * (tx + 0.5f - cx) + (ty + 0.5f - cy) * (ty + 0.5f - cy);
                }
            }
            for (int a = 1; a < nc; a++) {
                for (int b = a; b > 0 && dist[b] < dist[b - 1]; b--) {
                    float tf = dist[b]; dist[b] = dist[b - 1]; dist[b - 1] = tf;
                    Job tj = cand[b]; cand[b] = cand[b - 1]; cand[b - 1] = tj;
                }
            }
            for (int c = 0; c < nc; c++) {
                float px0 = pr.x + cand[c].tx * TILE / k, py0 = pr.y + cand[c].ty * TILE / k;
                bool visible = CheckCollisionRecs((Rectangle){ px0, py0, TILE / k, TILE / k }, area);
                WANT(cand[c], visible);
            }
        }
    }
#undef WANT
    for (int i = 0; i < d->nthreads; i++) if (d->is_working[i]) missing = true;
    memcpy(d->queue, jobs, sizeof(Job) * njobs);
    d->nqueue = njobs;
    if (njobs) pthread_cond_broadcast(&d->wake);
    pthread_mutex_unlock(&d->lock);
    d->busy = missing;

    /* ---- draw pages */
    BeginScissorMode((int)area.x, (int)area.y, (int)area.width, (int)area.height);
    DrawRectangleRec(area, T.page_bg);
    d->nvis = 0;
    for (int i = first; i >= 0 && i <= last; i++) {
        Page *pg = &d->pages[i];
        Rectangle pr = page_rect(d, i, area, x_base, dpi);
        DrawRectangleRec((Rectangle){ pr.x + 1, pr.y + 3, pr.width, pr.height }, (Color){ 0, 0, 0, 90 });
        DrawRectangleRec(pr, WHITE);

        if (pg->base.id) draw_part(pg->base, pr, d->zoom, pg->base_scale, 0, 0, pg->base.width, pg->base.height);
        else if (pg->failed) ui_text_in(F.ui, "Could not render this page", pr, 1, T.danger);
        // tiles from an earlier zoom (scaled) under the current ones
        for (int pass = 0; pass < 2; pass++) {
            for (int k = 0; k < d->ntiles; k++) {
                Tile *t = &d->tiles[k];
                if (t->page != i || (fabsf(t->scale - want) < 0.001f) != (pass == 1)) continue;
                float s = d->zoom / t->scale;
                Rectangle dst = { pr.x + t->x0 * s, pr.y + t->y0 * s, t->w * s, t->h * s };
                if (!CheckCollisionRecs(dst, area)) continue;
                t->used = d->frame;
                draw_part(t->tex, pr, d->zoom, t->scale, t->x0, t->y0, t->w, t->h);
            }
        }
        draw_hits(d, i, pr);
        draw_selection(d, i, pr);
        if (hover && !on_bar && (d->selecting || CheckCollisionPointRec(mouse, pr))) {   // over text: an I-beam
            fz_point p = { pg->ox + (mouse.x - pr.x) / d->zoom, pg->oy + (mouse.y - pr.y) / d->zoom };
            if (d->selecting || over_text(pg, p)) ui_set_cursor(MOUSE_CURSOR_IBEAM);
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
            if (ui_clicked(lr, NULL) && !d->sel_dragged) {   // a drag from a link selects its text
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

    /* ---- forget what is no longer needed */
    for (int k = d->ntiles - 1; k >= 0; k--) {
        Tile *t = &d->tiles[k];
        bool current = fabsf(t->scale - want) < 0.001f;
        // tiles of an older zoom go once the new ones are complete; others when out of reach
        if ((!current && !missing) || d->frame - t->used > 2) drop_tile(d, k);
    }
    for (int i = 0; i < d->npages; i++) {
        if (d->pages[i].base.id && (first < 0 || i < first - KEEP_AROUND || i > last + KEEP_AROUND)) {
            UnloadTexture(d->pages[i].base);
            d->pages[i].base = (Texture2D){ 0 };
        }
    }
    // display lists of distant pages (never wait for a worker that is building one)
    if (first >= 0 && pthread_mutex_trylock(&d->doc_lock) == 0) {
        for (int i = 0; i < d->npages; i++) {
            if (i >= first - KEEP_DLIST && i <= last + KEEP_DLIST) continue;
            if (d->dlist[i]) {
                fz_drop_display_list(ctx, d->dlist[i]);
                d->dlist[i] = NULL;
            }
            if (d->pages[i].text_loaded) {   // read again with the display list (copying reads it at once)
                if (d->pages[i].text) fz_drop_stext_page(ctx, d->pages[i].text);
                d->pages[i].text = NULL;
                d->pages[i].text_loaded = false;
            }
        }
        pthread_mutex_unlock(&d->doc_lock);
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
        ui_rounded(thumb, 1.0f, c);
    }
    return res;
}
