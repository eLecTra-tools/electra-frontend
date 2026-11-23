// links.c - Interpret the hyperlinks electra puts in lecture notes (slides, recordings, web)
#include "links.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

bool ends_with_ci(const char *s, const char *suffix) {
    size_t a = strlen(s), b = strlen(suffix);
    return a >= b && strcasecmp(s + a - b, suffix) == 0;
}

bool is_video_file(const char *p) {
    static const char *ext[] = { ".mp4", ".mkv", ".mov", ".m4v", ".webm", ".avi", ".mp3", ".m4a", ".wav", NULL };
    for (int i = 0; ext[i]; i++) if (ends_with_ci(p, ext[i])) return true;
    return false;
}

static void percent_decode(const char *in, char *out, int outlen) {
    int k = 0;
    for (; *in && k < outlen - 1; in++) {
        if (in[0] == '%' && isxdigit((unsigned char)in[1]) && isxdigit((unsigned char)in[2])) {
            char hex[3] = { in[1], in[2], 0 };
            out[k++] = (char)strtol(hex, NULL, 16);
            in += 2;
        } else {
            out[k++] = *in;
        }
    }
    out[k] = '\0';
}

double parse_time(const char *s) {
    int parts[3], n = 0;
    const char *p = s;
    while (n < 3) {
        char *end;
        long v = strtol(p, &end, 10);
        if (end == p) break;
        parts[n++] = (int)v;
        if (*end != ':') break;
        p = end + 1;
    }
    if (n == 3) return parts[0] * 3600.0 + parts[1] * 60.0 + parts[2];
    if (n == 2) return parts[0] * 60.0 + parts[1];
    if (n == 1) return parts[0];
    return 0;
}

// Copies the value of `key` from a query string like "a=1&b=2"
static bool query_param(const char *q, const char *key, char *out, int outlen) {
    size_t kl = strlen(key);
    for (const char *p = q; p && *p;) {
        if (strncmp(p, key, kl) == 0 && p[kl] == '=') {
            const char *v = p + kl + 1, *amp = strchr(v, '&');
            int n = amp ? (int)(amp - v) : (int)strlen(v);
            snprintf(out, outlen, "%.*s", n, v);
            return true;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return false;
}

static void strip_file_scheme(char *p) {
    if (strncmp(p, "file://", 7) == 0) memmove(p, p + 7, strlen(p + 7) + 1);
}

void parse_link(const char *uri, const char *doc_path, LinkTarget *t) {
    char u[4096];
    memset(t, 0, sizeof(*t));
    t->page = -1;
    percent_decode(uri, u, sizeof(u));
    if (strncmp(u, "file://", 7) != 0 && strstr(u, "://")) {
        // web addresses stay encoded; the fragment says where to go
        snprintf(t->path, sizeof(t->path), "%s", uri);
        char *hash = strchr(t->path, '#');
        const char *frag = "";
        char fbuf[64] = "";
        if (hash) {
            snprintf(fbuf, sizeof(fbuf), "%s", hash + 1);
            frag = fbuf;
        }
        char bare[LINK_PATH_LEN];   // without query and fragment
        snprintf(bare, sizeof(bare), "%s", t->path);
        bare[strcspn(bare, "?#")] = '\0';
        const char *host = strstr(bare, "://") + 3;
        int hl = (int)strcspn(host, "/");
        bool webex = hl > 10 && !strncmp(host + hl - 10, ".webex.com", 10) && strstr(host + hl, "/recording");
        if (webex) {   // a lecture recording on Webex: electra's notes add #t=MM:SS
            if (hash) *hash = '\0';
            t->kind = LK_VIDEO;
            if (!strncmp(frag, "t=", 2)) t->seconds = parse_time(frag + 2);
        } else if (ends_with_ci(bare, ".pdf")) {   // a course document on the web (WeBeep)
            if (hash) *hash = '\0';
            t->kind = LK_PDF;
            if (!strncmp(frag, "nameddest=", 10)) frag += 10;
            if (!strncmp(frag, "page=", 5)) t->page = atoi(frag + 5) - 1;
            else if (!strncmp(frag, "page%3D", 7)) t->page = atoi(frag + 7) - 1;
        } else {
            t->kind = LK_WEB;
            snprintf(t->path, sizeof(t->path), "%s", uri);
        }
        return;
    }
    strip_file_scheme(u);

    char *cut = u + strcspn(u, "?#");
    char rest[2048];
    snprintf(rest, sizeof(rest), "%s", cut);
    *cut = '\0';
    if (u[0] != '/') {   // relative to the document's folder
        char dir[LINK_PATH_LEN];
        snprintf(dir, sizeof(dir), "%s", doc_path);
        char *s = strrchr(dir, '/');
        if (s) *s = '\0';
        snprintf(t->path, sizeof(t->path), "%s/%s", dir, u);
    } else {
        snprintf(t->path, sizeof(t->path), "%s", u);
    }

    char val[LINK_PATH_LEN];
    const char *query = rest[0] == '?' ? rest + 1 : NULL;
    const char *frag = strchr(rest, '#');
    if (ends_with_ci(t->path, "player.html") && query && query_param(query, "v", val, sizeof(val))) {
        // electra's HTML player link: player.html?v=file:///video.mp4&t=MM:SS
        strip_file_scheme(val);
        snprintf(t->path, sizeof(t->path), "%s", val);
        t->kind = LK_VIDEO;
        if (query_param(query, "t", val, sizeof(val))) t->seconds = parse_time(val);
    } else if (is_video_file(t->path)) {
        t->kind = LK_VIDEO;
        if (frag && strncmp(frag, "#t=", 3) == 0) t->seconds = parse_time(frag + 3);
    } else if (ends_with_ci(t->path, ".pdf")) {
        t->kind = LK_PDF;
        // hyperref may turn "#page=N" into a named destination: "#nameddest=page%3DN" (decoded above)
        const char *f = frag ? frag + 1 : "";
        if (strncmp(f, "nameddest=", 10) == 0) f += 10;
        if (strncmp(f, "page=", 5) == 0) t->page = atoi(f + 5) - 1;
    }
}

