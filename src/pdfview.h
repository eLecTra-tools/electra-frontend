// pdfview.h - Continuous-scroll PDF viewer widget backed by MuPDF
#ifndef ELECTRA_PDFVIEW_H
#define ELECTRA_PDFVIEW_H

#include "raylib.h"
#include <stdbool.h>
#include <stddef.h>

typedef struct PdfDoc PdfDoc;

typedef struct {
    const char *clicked_uri;   // external link clicked this frame (owned by the document)
    const char *hover_uri;     // external link under the mouse
    int hover_page;            // internal link under the mouse: target page (0-based), else -1
    bool jumped;               // an internal link was followed this frame
    float prev_scroll;         // scroll position before the jump
    char *copied;              // the selected text, copied this frame (Cmd+C); malloc'd, the caller frees it
} PdfViewResult;

bool pdf_init(void);
void pdf_shutdown(void);

PdfDoc *pdf_open(const char *path, char *err, int errlen);
void pdf_close(PdfDoc *d);

const char *pdf_path(const PdfDoc *d);
const char *pdf_title(const PdfDoc *d);
int pdf_page_count(const PdfDoc *d);
int pdf_current_page(const PdfDoc *d);   // 0-based
float pdf_zoom(const PdfDoc *d);
bool pdf_is_fit_width(const PdfDoc *d);
float pdf_scroll(const PdfDoc *d);
float pdf_scroll_x(const PdfDoc *d);
size_t pdf_texture_bytes(const PdfDoc *d);   // GPU memory held by rendered pages
void pdf_release(PdfDoc *d);                  // frees rendered pages (redrawn when next shown)

// Where a document is shown: kept between runs, independent of the window's size
typedef struct {
    bool fit;                // fit width (zoom is then ignored)
    float zoom;
    int page;                // the page at the top of the view, and points into it
    float y, x;
} PdfPlace;
PdfPlace pdf_place(const PdfDoc *d);
bool pdf_outdated(PdfDoc *d);      // its file has been replaced or written again since it was read
PdfDoc *pdf_reload(PdfDoc *d);     // the document as it is now, at the same place, closing d; NULL (d stays) if it cannot be read
void pdf_set_place(PdfDoc *d, PdfPlace place);   // applied on the next pdf_view call

void pdf_goto_page(PdfDoc *d, int page); // applied on the next pdf_view call
void pdf_set_scroll(PdfDoc *d, float scroll);
void pdf_zoom_by(PdfDoc *d, float factor);
void pdf_set_zoom(PdfDoc *d, float zoom);   // 1.0 = 100%; disables fit width
void pdf_fit_width(PdfDoc *d);

PdfViewResult pdf_view(PdfDoc *d, Rectangle area, float dpi, bool input_enabled, bool keys);   // keys: the keyboard too

// Links on the pages visible in the last pdf_view call, with their screen rectangles
typedef struct {
    int page;                // 0-based page holding the link
    Rectangle rect;
    const char *uri;
    int target_page;         // internal destination or -1
} PdfLinkInfo;

int pdf_visible_links(const PdfDoc *d, PdfLinkInfo *out, int max);
bool pdf_busy(const PdfDoc *d);   // visible pages still waiting to be rasterized

// Text selection (drag on the pages; double click: a word, triple: a line; Cmd+A, Cmd+C, Esc)
bool pdf_has_selection(const PdfDoc *d);
char *pdf_selection_text(PdfDoc *d);   // malloc'd, NULL when nothing is selected
void pdf_select_all(PdfDoc *d);
void pdf_clear_selection(PdfDoc *d);

// Search: the matches of `query` (any case), found a few pages a frame while the document is drawn
// and highlighted; the first one from the page shown becomes current and is scrolled to. "" clears.
void pdf_find(PdfDoc *d, const char *query);
void pdf_find_step(PdfDoc *d, int dir);   // the next (1) or previous (-1) match, wrapping around
// current: 1-based, 0 none; count: found so far; done: every page searched
void pdf_find_status(const PdfDoc *d, int *current, int *count, bool *done);

#endif
