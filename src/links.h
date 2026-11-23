// links.h - Interpret the hyperlinks electra puts in lecture notes (slides, recordings, web)
#ifndef ELECTRA_LINKS_H
#define ELECTRA_LINKS_H

#include <stdbool.h>

#define LINK_PATH_LEN 2048

enum { LK_OTHER, LK_PDF, LK_VIDEO, LK_WEB };

typedef struct {
    int kind;
    char path[LINK_PATH_LEN];  // local file (or the URL itself for LK_WEB)
    int page;                  // LK_PDF: 0-based page, -1 if none
    double seconds;            // LK_VIDEO: start time
} LinkTarget;

bool ends_with_ci(const char *s, const char *suffix);
bool is_video_file(const char *path);
double parse_time(const char *s);   // "MM:SS", "H:MM:SS" or seconds

// Resolves `uri` (relative paths against doc_path's folder). Understands
// file://slides.pdf#page=N, video.mp4#t=MM:SS and player.html?v=<video>&t=MM:SS.
void parse_link(const char *uri, const char *doc_path, LinkTarget *t);

#endif
