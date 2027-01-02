// courses.c - Politecnico di Milano courses and recordings (see courses.h)
#include "courses.h"
#include "audiox.h"
#include "config.h"
#include "platform.h"
#include "video.h"
#include "web.h"

#include <ctype.h>
#include <pthread.h>
#include <stdatomic.h>
#include <dirent.h>
#include <ftw.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define WEBEEP_HOME "https://webeep.polimi.it/my/"
#define WEBEEP_PAGE "webeep.polimi.it/my"
#define LIST_FRESH (15 * 60)   // seconds RecMan's links stay usable after reading the list
// How long what was read stays current: a course page opens as saved (the recordings, documents
// and archives are not read again), and the course list is not checked quietly. The refresh
// button reads them at any time. Expired RecMan links are renewed when a recording plays.
#define PAGE_FRESH (30 * 60)
#define COURSES_FRESH (12 * 3600)
#define MAX_STREAMS 1024
#define MAX_POSITIONS 1024

Courses CO;

/* ================================================================ scripts run in the pages */

// Moodle web service calls with the page's session key (the same ones WeBeep's own pages make)
#define JS_MOODLE \
    "const clean = s => String(s ?? '').replace(/[\\t\\r\\n]+/g, ' ').trim();\n" \
    "const call = async (m, a) => {\n" \
    "  const r = await fetch(`/lib/ajax/service.php?sesskey=${M.cfg.sesskey}&info=${m}`, {method: 'POST',\n" \
    "    headers: {'Content-Type': 'application/json'}, body: JSON.stringify([{index: 0, methodname: m, args: a}])});\n" \
    "  const j = await r.json();\n" \
    "  if (!Array.isArray(j) || j[0].error) throw new Error((j[0] && j[0].exception && j[0].exception.message) || 'WeBeep refused the request');\n" \
    "  return j[0].data;\n" \
    "};\n"

// id, full name, hidden
static const char *JS_COURSES = JS_MOODLE
    "const d = await call('core_course_get_enrolled_courses_by_timeline_classification',\n"
    "  {offset: 0, limit: 0, classification: 'all', sort: 'fullname'});\n"
    "return d.courses.map(c => [c.id, clean(c.fullname), c.hidden ? 1 : 0].join('\\t')).join('\\n');\n";

// The course's recording links: RecMan archives ("S", module name, link) and Webex recordings
// linked directly ("W", module name, link text, link). Live classrooms (/meet/) are not recordings.
static const char *JS_SOURCES = JS_MOODLE
    "const st = JSON.parse(await call('core_courseformat_get_state', {courseid: Number(arg)}));\n"
    "const secs = st.section.filter(s => /registra|recording|videolez|lezioni/i.test(s.title)).map(s => s.id);\n"
    "const cms = st.cm.filter(m => (m.module === 'url' || m.module === 'page') &&\n"
    "  (secs.includes(m.sectionid) || /registra|recording|videolez/i.test(m.name)));\n"
    "const out = [], seen = new Set();\n"
    "const recman = h => /getservizio|recman/i.test(h);\n"
    "const webex = h => /webex\\.com\\//i.test(h) && /recordingservice|lsr\\.php|ldr\\.php|\\/nbr\\//i.test(h);\n"
    "for (const m of cms) {\n"
    "  const html = await fetch(`/mod/${m.module}/view.php?id=${m.id}&forceview=1`).then(r => r.text());\n"
    "  const doc = new DOMParser().parseFromString(html, 'text/html');\n"
    "  for (const a of doc.querySelectorAll('.urlworkaround a, #region-main a')) {\n"
    "    const h = a.href;\n"
    "    if (!h || seen.has(h)) continue;\n"
    "    if (recman(h)) { seen.add(h); out.push(['S', clean(m.name), h].join('\\t')); }\n"
    "    else if (webex(h)) { seen.add(h); out.push(['W', clean(m.name), clean(a.textContent) || clean(m.name), h].join('\\t')); }\n"
    "  }\n"
    "}\n"
    "return out.join('\\n');\n";

// The files and links on the course page, in page order: "F", section, folder, name, file name,
// link (a WeBeep file asked for with HEAD, which follows the redirect without downloading it), or
// "L", section, "", name, "", link for web links. Recordings and live classrooms are left out.
static const char *JS_MATERIALS = JS_MOODLE
    "const dec = s => new DOMParser().parseFromString(String(s ?? ''), 'text/html').documentElement.textContent;\n"
    "const st = JSON.parse(await call('core_courseformat_get_state', {courseid: Number(arg)}));\n"
    "const secTitle = {}; st.section.forEach(s => secTitle[s.id] = clean(dec(s.title)));\n"
    "const order = []; st.section.forEach(s => (s.cmlist || []).forEach(id => order.push(String(id))));\n"
    "const byId = {}; st.cm.forEach(m => byId[m.id] = m);\n"
    "const fileName = u => { try { return decodeURIComponent(new URL(u).pathname.split('/').pop()); } catch (e) { return ''; } };\n"
    "const skip = h => /getservizio|recman|webex\\.com/i.test(h);\n"
    "const jobs = order.map(id => byId[id]).filter(m => m && m.uservisible !== false && ['resource', 'folder', 'url'].includes(m.module)).map(async m => {\n"
    "  const sec = secTitle[m.sectionid] || '', name = clean(dec(m.name));\n"
    "  if (m.module === 'resource') {\n"
    "    const r = await fetch(`/mod/resource/view.php?id=${m.id}&redirect=1`, {method: 'HEAD'});\n"
    "    const f = /pluginfile\\.php/.test(r.url) ? fileName(r.url) : '';\n"
    "    return f ? [['F', sec, '', name, f, r.url]] : [['L', sec, '', name, '', `${location.origin}/mod/resource/view.php?id=${m.id}`]];\n"
    "  }\n"
    "  const html = await fetch(`/mod/${m.module}/view.php?id=${m.id}&forceview=1`).then(r => r.text());\n"
    "  const doc = new DOMParser().parseFromString(html, 'text/html');\n"
    "  if (m.module === 'folder')\n"
    "    return [...doc.querySelectorAll('#region-main a[href*=\"pluginfile.php\"]')].map(a => ['F', sec, name, clean(a.textContent) || fileName(a.href), fileName(a.href), a.href]);\n"
    "  const a = doc.querySelector('.urlworkaround a') || doc.querySelector('#region-main a[href^=\"http\"]');\n"
    "  return a && !skip(a.href) ? [['L', sec, '', name, '', a.href]] : [];\n"
    "});\n"
    "return (await Promise.all(jobs)).flat().map(f => f.join('\\t')).join('\\n');\n";

// RecMan's table, every page of it: date, kind, topic, duration, size, play link
static const char *JS_RECMAN =
    "const clean = s => String(s ?? '').replace(/\\s+/g, ' ').trim();\n"
    "let doc = document;\n"
    "const all = [...document.querySelectorAll('a')].find(a => a.textContent.trim() === 'tutte');\n"
    "if (all) doc = new DOMParser().parseFromString(await fetch(all.href).then(r => r.text()), 'text/html');\n"
    "const rows = [...doc.querySelectorAll('tr')].filter(tr => !tr.querySelector('table') && tr.querySelector('a[href*=\"evn_preview_link\"]'));\n"
    "return rows.map(tr => {\n"
    "  const td = [...tr.querySelectorAll('td')].map(t => clean(t.textContent));\n"
    "  const a = tr.querySelector('a[href*=\"evn_preview_link\"]');\n"
    "  return [td[1], td[3], td[4], td[6], td[7], new URL(a.getAttribute('href'), location.href).href].join('\\t');\n"
    "}).join('\\n');\n";

// On a Webex recording page: its stream. Fields: playback path, MP4 link, download prevented,
// download allowed, playback allowed, duration (ms), name.
static const char *JS_STREAM =
    "document.querySelectorAll('video, audio').forEach(v => { v.muted = true; v.pause(); });\n"
    // Webex lands on /recording/playback/<id>, then rewrites it to /recording/<id>/playback
    "const sleep = ms => new Promise(r => setTimeout(r, ms));\n"
    "for (let i = 0; i < 30 && !/\\/[0-9a-f]{32}\\/playback/.test(location.pathname); i++) await sleep(200);\n"
    "const id = (location.pathname.match(/\\/([0-9a-f]{32})(?:\\/|$)/) || [])[1];\n"
    "if (!id) throw new Error('Not a Webex recording page: ' + location.host + location.pathname);\n"
    "const site = (location.pathname.match(/sites\\/([^/]+)/) || [])[1] || location.hostname.split('.')[0];\n"
    "let r, err;\n"
    "for (let i = 0; i < 3 && !r; i++) {\n"
    "  try { r = await fetch(`/webappng/api/v1/recordings/${id}/stream?siteurl=${site}`, {credentials: 'include'}); }\n"
    "  catch (e) { err = e; await sleep(1000); }\n"
    "}\n"
    "if (!r) throw new Error(err.message + ' at ' + location.host + location.pathname);\n"
    "if (!r.ok) throw new Error('Webex answered ' + r.status);\n"
    "const s = await r.json();\n"
    "const clean = v => String(v ?? '').replace(/[\\t\\r\\n]+/g, ' ').trim();\n"
    "return [`${location.origin}/recordingservice/sites/${site}/recording/${id}/playback`, s.fallbackPlaySrc || '',\n"
    "  s.preventDownload || s.enforcePreventDownload ? 1 : 0, s.plainToDownload ? 1 : 0, s.plainToPlayback === false ? 0 : 1,\n"
    "  s.duration || 0, clean(s.recordName)].join('\\t');\n";

/* ================================================================ small helpers */

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void copy(char *dst, size_t n, const char *src) { snprintf(dst, n, "%s", src ? src : ""); }
#define COPY(dst, src) copy(dst, sizeof(dst), src)

static int split(char *line, char **f, int max) {
    int n = 0;
    f[n++] = line;
    for (char *p = line; *p && n < max; p++) {
        if (*p == '\t') {
            *p = '\0';
            f[n++] = p + 1;
        }
    }
    return n;
}

static void cache_path(char *out, int outlen, const char *name) {
    char dir[2048];
    plat_config_dir(dir, sizeof(dir));
    snprintf(out, outlen, "%s/polimi/%s", dir, name);
}

static void ensure_cache_dir(void) {
    char dir[2048], sub[2100];
    plat_config_dir(dir, sizeof(dir));
    char parent[2048];
    COPY(parent, dir);
    char *slash = strrchr(parent, '/');
    if (slash) {
        *slash = '\0';
        mkdir(parent, 0755);
    }
    mkdir(dir, 0755);
    snprintf(sub, sizeof(sub), "%s/polimi", dir);
    mkdir(sub, 0700);   // RecMan links in it act as session tokens for a while
}

static char *read_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = malloc(n + 1);
    if (buf && fread(buf, 1, n, f) != (size_t)n) n = 0;
    if (buf) buf[n] = '\0';
    fclose(f);
    return buf;
}

static void write_file(const char *path, const char *text) {
    ensure_cache_dir();
    char tmp[2100];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fputs(text, f);
    fclose(f);
    rename(tmp, path);
}

static void trim_end(char *s) {
    size_t n = strlen(s);
    while (n && s[n - 1] == ' ') s[--n] = '\0';
}

// Cuts a trailing "(...)" or "{...}" group off s and copies its inside to out
static bool cut_group(char *s, char open, char close, char *out, size_t outlen) {
    trim_end(s);
    size_t n = strlen(s);
    if (!n || s[n - 1] != close) return false;
    int depth = 0;
    for (int i = (int)n - 1; i >= 0; i--) {
        if (s[i] == close) depth++;
        else if (s[i] == open && --depth == 0) {
            s[n - 1] = '\0';
            if (out) snprintf(out, outlen, "%s", s + i + 1);
            s[i] = '\0';
            trim_end(s);
            return true;
        }
    }
    return false;
}

// WeBeep titles come as
//   "ARTIFICIAL NEURAL NETWORKS AND DEEP LEARNING (054307 +056869 BORACCHI-MATTEUCCI) [2026-27]"
//   "051289 - ECONOMIA E ORGANIZZAZIONE AZIENDALE (BONI LEONARDO) [2023-24]"
//   "051589 - MODEL IDENTIFICATION ... - 2ND MODULE (SAVARESI SERGIO MATTEO) {051587 - ... [sezione A]} [2026-27]"
static void parse_course_name(const char *full, Course *c) {
    char s[512], code[32] = "", people[192] = "";
    COPY(s, full);
    c->year[0] = c->detail[0] = '\0';
    trim_end(s);
    char *br = strrchr(s, '[');
    if (br && isdigit((unsigned char)br[1]) && strchr(br, ']')) {
        *strchr(br, ']') = '\0';
        COPY(c->year, br + 1);
        *br = '\0';
    }
    cut_group(s, '{', '}', NULL, 0);   // the course this module belongs to
    cut_group(s, '(', ')', people, sizeof(people));
    char *p = s;
    size_t digits = strspn(p, "0123456789");
    if (digits >= 5 && !strncmp(p + digits, " - ", 3)) {
        snprintf(code, sizeof(code), "%.*s", (int)digits, p);
        memmove(s, p + digits + 3, strlen(p + digits + 3) + 1);
    }
    snprintf(c->detail, sizeof(c->detail), "%s%s%s", code, code[0] && people[0] ? " " : "", people);

    // WeBeep titles are upper case: "Artificial Neural Networks and Deep Learning"
    static const char *small[] = { "and", "of", "the", "for", "in", "to", "a", "an", "on", "with", "di", "e", "ed", "del",
                                   "della", "dei", "delle", "degli", "per", "la", "il", "le", "lo", "gli", "con", "da",
                                   "al", "alla", "nel", "nella", "dell", NULL };
    bool upper = true;
    for (char *p = s; *p; p++) if (islower((unsigned char)*p)) upper = false;
    if (upper) {
        bool first = true;
        for (char *w = s; *w;) {
            char *e = w;
            while (*e && *e != ' ' && *e != '-' && *e != '\'' && *e != '/') e++;
            size_t len = e - w;
            bool roman = len > 0 && strspn(w, "IVX") >= len;
            bool digits = false;
            for (char *q = w; q < e; q++) if (isdigit((unsigned char)*q)) digits = true;
            if (!roman && !digits) {
                for (char *q = w; q < e; q++) *q = (char)tolower((unsigned char)*q);
                bool is_small = false;
                for (int i = 0; small[i]; i++) if (strlen(small[i]) == len && !strncmp(w, small[i], len)) is_small = true;
                if (len && (first || !is_small)) *w = (char)toupper((unsigned char)*w);
            }
            first = false;
            w = *e ? e + 1 : e;
        }
    }
    COPY(c->name, s);
}

static void transfer_key(const char *link, char *out, int outlen) {
    const char *t = strstr(link, "transfer_id=");
    if (!t) {
        snprintf(out, outlen, "%s", link);
        return;
    }
    t += strlen("transfer_id=");
    int n = (int)strcspn(t, "&#");
    snprintf(out, outlen, "recman:%.*s", n, t);
}

/* ================================================================ stream links and positions */

typedef struct { char key[160]; char path[256]; char title[256]; bool no_download; } StreamEntry;
static StreamEntry streams[MAX_STREAMS];
static int nstreams;

typedef struct { char path[256]; double t, duration; } Position;
static Position positions[MAX_POSITIONS];
static int npositions;

static void load_streams(void) {
    char path[2100];
    cache_path(path, sizeof(path), "streams.tsv");
    char *text = read_file(path), *save = NULL;
    nstreams = 0;
    for (char *line = text ? strtok_r(text, "\n", &save) : NULL; line && nstreams < MAX_STREAMS; line = strtok_r(NULL, "\n", &save)) {
        char *f[4];
        int n = split(line, f, 4);
        if (n < 3) continue;
        COPY(streams[nstreams].key, f[0]);
        COPY(streams[nstreams].path, f[1]);
        COPY(streams[nstreams].title, f[2]);
        streams[nstreams].no_download = n > 3 && !strcmp(f[3], "no-download");
        nstreams++;
    }
    free(text);
}

static StreamEntry *find_stream(const char *key, const char *path) {
    for (int i = 0; i < nstreams; i++)
        if ((key && !strcmp(streams[i].key, key)) || (path && !strcmp(streams[i].path, path))) return &streams[i];
    return NULL;
}

static void save_streams(void) {
    size_t cap = (size_t)nstreams * 700 + 1, len = 0;
    char *text = malloc(cap);
    if (!text) return;
    text[0] = '\0';
    for (int i = 0; i < nstreams; i++)
        len += snprintf(text + len, cap - len, "%s\t%s\t%s%s\n", streams[i].key, streams[i].path, streams[i].title,
                        streams[i].no_download ? "\tno-download" : "");
    char path[2100];
    cache_path(path, sizeof(path), "streams.tsv");
    write_file(path, text);
    free(text);
}

static void remember_stream(const char *key, const char *path, const char *title, bool no_download) {
    StreamEntry *e = find_stream(key, NULL);
    if (!e) {
        if (nstreams == MAX_STREAMS) memmove(&streams[0], &streams[1], sizeof(streams[0]) * --nstreams);
        e = &streams[nstreams++];
    }
    COPY(e->key, key);
    COPY(e->path, path);
    COPY(e->title, title);
    e->no_download = no_download;
    save_streams();
}

static void forget_stream(const char *key) {
    StreamEntry *e = find_stream(key, NULL);
    if (!e) return;
    memmove(e, e + 1, sizeof(*e) * (&streams[nstreams] - e - 1));
    nstreams--;
    save_streams();
}

static void load_positions(void) {
    char path[2100];
    cache_path(path, sizeof(path), "positions.tsv");
    char *text = read_file(path), *save = NULL;
    npositions = 0;
    for (char *line = text ? strtok_r(text, "\n", &save) : NULL; line && npositions < MAX_POSITIONS; line = strtok_r(NULL, "\n", &save)) {
        char *f[3];
        if (split(line, f, 3) < 3) continue;
        COPY(positions[npositions].path, f[0]);
        positions[npositions].t = atof(f[1]);
        positions[npositions].duration = atof(f[2]);
        npositions++;
    }
    free(text);
}

const char *courses_stream_of(const Recording *r) {
    StreamEntry *e = find_stream(r->key, NULL);
    return e ? e->path : NULL;
}

double courses_position(const char *path, double *duration) {
    for (int i = 0; i < npositions; i++) {
        if (!strcmp(positions[i].path, path)) {
            if (duration) *duration = positions[i].duration;
            return positions[i].t;
        }
    }
    if (duration) *duration = 0;
    return 0;
}

void courses_save_position(const char *path, double t, double duration) {
    Position *p = NULL;
    for (int i = 0; i < npositions; i++) if (!strcmp(positions[i].path, path)) p = &positions[i];
    if (p && (int)p->t == (int)t && p->duration == duration) return;
    if (!p) {
        if (npositions == MAX_POSITIONS) memmove(&positions[0], &positions[1], sizeof(positions[0]) * --npositions);
        p = &positions[npositions++];
        COPY(p->path, path);
    }
    p->t = t;
    p->duration = duration;
    size_t cap = (size_t)npositions * 300 + 1, len = 0;
    char *text = malloc(cap);
    if (!text) return;
    text[0] = '\0';
    for (int i = 0; i < npositions; i++)
        len += snprintf(text + len, cap - len, "%s\t%.1f\t%.1f\n", positions[i].path, positions[i].t, positions[i].duration);
    char file[2100];
    cache_path(file, sizeof(file), "positions.tsv");
    write_file(file, text);
    free(text);
}

/* ================================================================ cached lists */

static void parse_courses(char *text) {
    CO.ncourses = 0;
    char *save = NULL;
    for (char *line = strtok_r(text, "\n", &save); line && CO.ncourses < MAX_COURSES; line = strtok_r(NULL, "\n", &save)) {
        char *f[3];
        if (split(line, f, 3) < 3 || atoi(f[2])) continue;   // hidden from the user's dashboard
        Course *c = &CO.courses[CO.ncourses++];
        c->id = atoi(f[0]);
        parse_course_name(f[1], c);
    }
}

static void course_file(int id, char *out, int outlen) {
    char name[64];
    snprintf(name, sizeof(name), "course-%d.tsv", id);
    cache_path(out, outlen, name);
}

static void save_course(void) {
    if (CO.open < 0) return;
    size_t cap = (size_t)(CO.nsources + 1) * 1400 + (size_t)CO.nrecs * 1700 + (size_t)CO.nmaterials * 1900 + 1, len = 0;
    char *text = malloc(cap);
    if (!text) return;
    text[0] = '\0';
    if (CO.updated) len += snprintf(text + len, cap - len, "U\t%lld\n", CO.updated);
    for (int i = 0; i < CO.nsources; i++) len += snprintf(text + len, cap - len, "S\t%s\t%s\n", CO.sources[i].title, CO.sources[i].url);
    for (int i = 0; i < CO.nmaterials; i++) {
        CourseFile *m = &CO.materials[i];
        len += snprintf(text + len, cap - len, "M\t%s\t%s\t%s\t%s\t%s\n", m->section, m->folder, m->name, m->file, m->url);
    }
    for (int i = 0; i < CO.nrecs; i++) {
        Recording *r = &CO.recs[i];
        len += snprintf(text + len, cap - len, "R\t%d\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n", r->source, r->key, r->date, r->kind, r->title,
                        r->duration, r->size, r->link);
    }
    char path[2100];
    course_file(CO.courses[CO.open].id, path, sizeof(path));
    write_file(path, text);
    free(text);
}

static void load_course(int id) {
    CO.nsources = CO.nrecs = CO.nmaterials = 0;
    CO.updated = 0;
    char path[2100];
    course_file(id, path, sizeof(path));
    char *text = read_file(path), *save = NULL;
    for (char *line = text ? strtok_r(text, "\n", &save) : NULL; line; line = strtok_r(NULL, "\n", &save)) {
        char *f[10];
        int n = split(line, f, 10);
        if (!strcmp(f[0], "U") && n >= 2) {
            CO.updated = atoll(f[1]);
        } else if (!strcmp(f[0], "S") && n >= 3 && CO.nsources < MAX_SOURCES) {
            Source *s = &CO.sources[CO.nsources++];
            memset(s, 0, sizeof(*s));
            COPY(s->title, f[1]);
            COPY(s->url, f[2]);
        } else if (!strcmp(f[0], "M") && n >= 6 && CO.nmaterials < MAX_MATERIALS) {
            CourseFile *m = &CO.materials[CO.nmaterials++];
            COPY(m->section, f[1]);
            COPY(m->folder, f[2]);
            COPY(m->name, f[3]);
            COPY(m->file, f[4]);
            COPY(m->url, f[5]);
        } else if (!strcmp(f[0], "R") && n >= 9 && CO.nrecs < MAX_RECS) {
            Recording *r = &CO.recs[CO.nrecs++];
            r->source = atoi(f[1]);
            COPY(r->key, f[2]);
            COPY(r->date, f[3]);
            COPY(r->kind, f[4]);
            COPY(r->title, f[5]);
            COPY(r->duration, f[6]);
            COPY(r->size, f[7]);
            COPY(r->link, f[8]);
            if (r->source >= CO.nsources) CO.nrecs--;
        }
    }
    free(text);
}

/* ================================================================ requests: the web or the fixtures */

enum { T_NONE, T_COURSES, T_SOURCES, T_MATERIALS, T_RECMAN, T_STREAM };

static const char *fake_dir;
static int task;
static bool task_sign_in;
static double fake_at;
static char *fake_result;
static char fake_file[2100];     // the answer to a request that may sign in, while its pretended window is open
static WebState fake_state;
static char fake_url[2100], fake_arg[64];

// "<file>.once": the next request for it meets a sign-in page, those after it do not
static bool fake_once(const char *file) {
    char once[2200];
    snprintf(once, sizeof(once), "%s.once", file);
    return remove(once) == 0;
}

static void fake_answer(int kind, const char *url, const char *arg) {
    char file[2100], name[256] = "";
    const char *last = url ? strrchr(url, '/') : NULL;
    if (kind == T_COURSES) snprintf(name, sizeof(name), "courses.tsv");
    else if (kind == T_SOURCES) snprintf(name, sizeof(name), "sources-%s.tsv", arg);
    else if (kind == T_MATERIALS) snprintf(name, sizeof(name), "materials-%s.tsv", arg);
    else if (kind == T_RECMAN) snprintf(name, sizeof(name), "recman-%s.tsv", last ? last + 1 : "");
    else snprintf(name, sizeof(name), "stream-%s.tsv", last ? last + 1 : "");
    snprintf(file, sizeof(file), "%s/%s", fake_dir, name);
    fake_file[0] = '\0';
    char *text = fake_once(file) ? strdup("SIGN-IN") : read_file(file);
    fake_at = now_s() + 0.3;
    if (!text) {
        fake_state = WEB_FAILED;
        char msg[300];
        snprintf(msg, sizeof(msg), "no fixture %s", name);
        fake_result = strdup(msg);
        return;
    }
    size_t n = strlen(text);
    while (n && (text[n - 1] == '\n' || text[n - 1] == '\r')) text[--n] = '\0';
    if (!strcmp(text, "WINDOW") && task_sign_in) {   // the sign-in window opens, until the file holds something else
        free(text);
        COPY(fake_file, file);
        return;
    }
    if (!strcmp(text, "CANCELLED")) {   // the user closed it
        free(text);
        fake_state = WEB_FAILED;
        fake_result = strdup(WEB_CANCELLED);
        return;
    }
    if (!strcmp(text, "SIGN-IN") || !strcmp(text, "WINDOW")) {
        fake_state = WEB_SIGN_IN;
        free(text);
        fake_result = strdup("Sign-in needed");
        return;
    }
    fake_state = WEB_DONE;
    if (kind == T_STREAM) {   // the MP4 link is a file next to the fixtures
        char *f[7], line[4096];
        COPY(line, text);
        if (split(line, f, 7) == 7 && f[1][0] != '/' && !strstr(f[1], "://")) {
            char out[8192];
            snprintf(out, sizeof(out), "%s\t%s/%s\t%s\t%s\t%s\t%s\t%s", f[0], fake_dir, f[1], f[2], f[3], f[4], f[5], f[6]);
            free(text);
            text = strdup(out);
        }
    }
    fake_result = text;
}

static bool task_start(int kind, const char *url, const char *want, const char *js, const char *arg, bool may_sign_in, double timeout) {
    task = kind;
    task_sign_in = may_sign_in;
    if (fake_dir) {
        snprintf(fake_url, sizeof(fake_url), "%s", url ? url : "");
        snprintf(fake_arg, sizeof(fake_arg), "%s", arg ? arg : "");
        fake_answer(kind, url, arg);
        return true;
    }
    if (web_start(url, want, js, arg, may_sign_in, timeout)) return true;
    task = T_NONE;
    return false;
}

static WebState task_poll(char **result) {
    if (!task) return WEB_IDLE;
    if (fake_dir) {
        if (now_s() < fake_at) return WEB_BUSY;
        if (fake_file[0]) {   // the pretended sign-in window: has the test closed it?
            char *text = read_file(fake_file);
            bool open = !text || !strncmp(text, "WINDOW", 6);
            free(text);
            if (!open) fake_answer(task, fake_url, fake_arg);
            return WEB_BUSY;
        }
        *result = fake_result;
        fake_result = NULL;
        return fake_state;
    }
    return web_poll(result);
}

static void task_cancel(void) {
    fake_file[0] = '\0';
    if (!task) return;
    if (fake_dir) {
        free(fake_result);
        fake_result = NULL;
    } else {
        web_cancel();
        char *r = NULL;
        web_poll(&r);
        free(r);
    }
    task = T_NONE;
}

/* ================================================================ opening streams off the main thread */

typedef struct {
    atomic_int refs;         // the thread and the main thread; the last one out frees it
    atomic_bool cancel, done;
    VDec *dec;
    char err[256];
    char url[4096];
    StreamReady info;
} Opener;

static Opener *opener;

static void opener_release(Opener *o) {
    if (atomic_fetch_sub(&o->refs, 1) != 1) return;
    vdec_close(o->dec);
    free(o);
}

static void *opener_main(void *arg) {
    Opener *o = arg;
    o->dec = video_open_decoder(o->url, &o->cancel, o->err, sizeof(o->err));
    atomic_store(&o->done, true);
    opener_release(o);
    return NULL;
}

static void opener_abandon(void) {
    if (!opener) return;
    atomic_store(&opener->cancel, true);
    opener_release(opener);
    opener = NULL;
}

static bool opener_start(const char *url, const StreamReady *info) {
    opener_abandon();
    Opener *o = calloc(1, sizeof(*o));
    if (!o) return false;
    atomic_init(&o->refs, 2);
    COPY(o->url, url);
    o->info = *info;
    pthread_t th;
    if (pthread_create(&th, NULL, opener_main, o) != 0) {
        free(o);
        return false;
    }
    pthread_detach(th);
    opener = o;
    return true;
}

/* ================================================================ operations */

enum { OP_NONE, OP_COURSES, OP_COURSE, OP_PLAY, OP_STREAM };

typedef struct {
    int kind;
    bool may_sign_in;        // a sign-in page opens the window
    bool retried;            // it stopped at a sign-in page and was asked again
    bool exact;              // OP_PLAY: from `seconds` on, not from where it was left
    bool never_ask;          // not even then does the window open (nobody is looking at what it is for)
    int source;              // OP_COURSE: the source being listed; OP_PLAY: the source relisted first
    bool listed_sources;     // OP_COURSE: the course page was read
    bool listed_materials;   // OP_COURSE: its files and links too
    bool incomplete;         // OP_COURSE: a part could not be read (the page is not current)
    bool from_cache;         // OP_PLAY: the link came from the stream cache
    char key[160];           // OP_PLAY: the recording
    char path[2048];         // OP_STREAM: playback page; OP_PLAY: set once known
    char title[256];
    double seconds;          // OP_STREAM: where to continue
    bool replace;            // OP_STREAM: a tab is waiting for a new link
    bool fetch;              // OP_PLAY: for a download (transcription), not to play
    char dest[2048];         // fetch: where the recording goes
    char course[256];        // fetch: the course it belongs to
    bool audio;              // fetch: only the sound, into a temporary WAV (recordings streamed)
} Op;

// Recordings waiting for their turn to be fetched (one Webex request at a time)
#define MAX_FETCHES 64
static Op fetches[MAX_FETCHES];
static int nfetches;
static void queue_video(const Op *f, const char *url, const char *webex_page);

static Op op, pending;
static bool declined;   // the user closed the sign-in window: only what they do opens it again
static char message[512];

static void say(const char *fmt, const char *arg) {
    if (!message[0]) snprintf(message, sizeof(message), fmt, arg);
}

static void op_step(void);

static void op_end(void) {
    op.kind = OP_NONE;
    if (pending.kind != OP_NONE) {
        op = pending;
        pending.kind = OP_NONE;
        op_step();
    } else if (nfetches) {
        op = fetches[0];
        memmove(&fetches[0], &fetches[1], sizeof(Op) * --nfetches);
        op_step();
    }
}

static void op_start(Op o) {
    bool playing = op.kind == OP_PLAY || op.kind == OP_STREAM;
    bool listing = o.kind == OP_COURSES || o.kind == OP_COURSE;
    if (playing && listing) {   // lists wait for the video
        pending = o;
        return;
    }
    if (op.kind == OP_COURSE && !listing && CO.course_loading) pending = op;   // continue listing afterwards
    else if (pending.kind != OP_NONE && listing) pending.kind = OP_NONE;
    task_cancel();
    if (op.kind == OP_COURSES) CO.loading = false;
    if (op.kind == OP_COURSE) {
        CO.course_loading = CO.materials_loading = false;
        for (int i = 0; i < CO.nsources; i++) CO.sources[i].loading = false;
    }
    if (o.may_sign_in) declined = false;
    if ((op.kind == OP_PLAY && !op.fetch) || (op.kind == OP_STREAM && !op.replace)) CO.opening[0] = '\0';
    if (op.kind == OP_PLAY && op.fetch && nfetches < MAX_FETCHES) {   // interrupted: it goes first again
        memmove(&fetches[1], &fetches[0], sizeof(Op) * nfetches++);
        fetches[0] = op;
        op.fetch = false;
    }
    op = o;
    if ((o.kind == OP_PLAY && !o.fetch) || (o.kind == OP_STREAM && !o.replace)) {   // a recording to show
        StreamEntry *e = o.kind == OP_PLAY ? find_stream(o.key, NULL) : NULL;
        COPY(CO.opening, o.kind == OP_PLAY ? o.key : o.path);
        COPY(CO.opening_title, o.title);
        COPY(CO.opening_path, o.kind == OP_STREAM ? o.path : e ? e->path : "");
        COPY(CO.opening_step, "Opening");
    }
    op_step();
}

static Recording *find_rec(const char *key) {
    for (int i = 0; i < CO.nrecs; i++) if (!strcmp(CO.recs[i].key, key)) return &CO.recs[i];
    return NULL;
}

static void start_recman(int source) {
    CO.sources[source].loading = true;
    CO.sources[source].failed = false;
    task_start(T_RECMAN, CO.sources[source].url, "recman_frontend", JS_RECMAN, NULL, op.may_sign_in, 45);
}

static void start_stream(const char *link) {
    COPY(CO.opening_step, "Connecting to Webex");
    task_start(T_STREAM, link, "/recording/", JS_STREAM, NULL, op.may_sign_in, 45);
}

// Starts the next request of the current operation, or ends it
static void op_step(void) {
    switch (op.kind) {
    case OP_COURSES:
        CO.loading = true;
        CO.error[0] = '\0';
        task_start(T_COURSES, web_at(WEBEEP_PAGE) ? NULL : WEBEEP_HOME, WEBEEP_PAGE, JS_COURSES, NULL, op.may_sign_in, 40);
        break;
    case OP_COURSE: {
        if (CO.open < 0) {
            op_end();
            break;
        }
        CO.course_loading = true;
        CO.course_error[0] = '\0';
        char id[32];
        snprintf(id, sizeof(id), "%d", CO.courses[CO.open].id);
        if (!op.listed_sources) {
            task_start(T_SOURCES, web_at(WEBEEP_PAGE) ? NULL : WEBEEP_HOME, WEBEEP_PAGE, JS_SOURCES, id, op.may_sign_in, 60);
            break;
        }
        if (!op.listed_materials) {
            CO.materials_loading = true;
            task_start(T_MATERIALS, web_at(WEBEEP_PAGE) ? NULL : WEBEEP_HOME, WEBEEP_PAGE, JS_MATERIALS, id, op.may_sign_in, 90);
            break;
        }
        while (op.source < CO.nsources && !CO.sources[op.source].url[0]) op.source++;
        if (op.source < CO.nsources) {
            start_recman(op.source);
            break;
        }
        CO.course_loading = false;
        if (!op.incomplete) {   // read in full: current for a while
            CO.updated = (long long)time(NULL);
            save_course();
        }
        op_end();
        break;
    }
    case OP_PLAY: {
        Recording *r = find_rec(op.key);
        if (!r) {
            say("%s", op.fetch ? "Open its course again to transcribe the recording" : "The recording is no longer listed");
            if (!op.fetch) CO.opening[0] = '\0';
            op_end();
            break;
        }
        StreamEntry *e = op.from_cache ? NULL : find_stream(r->key, NULL);
        if (e && op.source < 0) {   // played before: straight to its Webex page
            op.from_cache = true;
            start_stream(e->path);
            break;
        }
        op.from_cache = false;
        Source *s = &CO.sources[r->source];
        if (s->url[0] && op.source < 0 && now_s() - s->listed > LIST_FRESH) {   // RecMan's links have expired
            op.source = r->source;
            COPY(CO.opening_step, "Opening the archive");
            start_recman(r->source);
            break;
        }
        start_stream(r->link);
        break;
    }
    case OP_STREAM:
        start_stream(op.path);
        break;
    default:
        break;
    }
}

static void got_sources(char *text) {
    Source old[MAX_SOURCES];
    int nold = CO.nsources;
    memcpy(old, CO.sources, sizeof(old));
    Recording *recs = malloc(sizeof(Recording) * MAX_RECS);
    if (!recs) return;
    int nrecs = 0;

    CO.nsources = 0;
    char *save = NULL;
    for (char *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *f[4];
        int n = split(line, f, 4);
        if (!strcmp(f[0], "S") && n >= 3 && CO.nsources < MAX_SOURCES) {
            Source *s = &CO.sources[CO.nsources];
            memset(s, 0, sizeof(*s));
            COPY(s->title, f[1]);
            COPY(s->url, f[2]);
            for (int i = 0; i < nold; i++) {   // keep what was listed before until it is read again
                if (strcmp(old[i].url, s->url) != 0) continue;
                s->listed = old[i].listed;
                for (int j = 0; j < CO.nrecs && nrecs < MAX_RECS; j++) {
                    if (CO.recs[j].source != i) continue;
                    recs[nrecs] = CO.recs[j];
                    recs[nrecs++].source = CO.nsources;
                }
            }
            CO.nsources++;
        } else if (!strcmp(f[0], "W") && n >= 4 && nrecs < MAX_RECS) {
            int si = -1;   // direct links are grouped by the course module listing them
            for (int i = 0; i < CO.nsources; i++) if (!CO.sources[i].url[0] && !strcmp(CO.sources[i].title, f[1])) si = i;
            if (si < 0) {
                if (CO.nsources == MAX_SOURCES) continue;
                si = CO.nsources++;
                memset(&CO.sources[si], 0, sizeof(Source));
                COPY(CO.sources[si].title, f[1]);
            }
            Recording *r = &recs[nrecs++];
            memset(r, 0, sizeof(*r));
            r->source = si;
            COPY(r->key, f[3]);
            COPY(r->title, f[2]);
            COPY(r->link, f[3]);
            COPY(r->kind, "Webex");
        }
    }
    memcpy(CO.recs, recs, sizeof(Recording) * nrecs);
    CO.nrecs = nrecs;
    free(recs);
}

static void got_materials(char *text) {
    CO.nmaterials = 0;
    char *save = NULL;
    for (char *line = strtok_r(text, "\n", &save); line && CO.nmaterials < MAX_MATERIALS; line = strtok_r(NULL, "\n", &save)) {
        char *f[6];
        if (split(line, f, 6) < 6 || !f[5][0]) continue;
        CourseFile *m = &CO.materials[CO.nmaterials++];
        COPY(m->section, f[1]);
        COPY(m->folder, f[2]);
        COPY(m->name, f[3]);
        COPY(m->file, !strcmp(f[0], "F") ? f[4] : "");
        COPY(m->url, f[5]);
    }
}

static void got_recman(int source, char *text) {
    Recording *recs = malloc(sizeof(Recording) * MAX_RECS);
    if (!recs) return;
    int nrecs = 0, at = -1;
    for (int i = 0; i < CO.nrecs; i++) {   // the other sources' recordings stay in their place
        if (CO.recs[i].source == source) {
            if (at < 0) at = nrecs;
            continue;
        }
        recs[nrecs++] = CO.recs[i];
    }
    if (at < 0) at = nrecs;
    Recording *fresh = malloc(sizeof(Recording) * MAX_RECS);
    if (!fresh) {
        free(recs);
        return;
    }
    int nfresh = 0;
    char *save = NULL;
    for (char *line = strtok_r(text, "\n", &save); line && nfresh < MAX_RECS; line = strtok_r(NULL, "\n", &save)) {
        char *f[6];
        if (split(line, f, 6) < 6) continue;
        Recording *r = &fresh[nfresh++];
        memset(r, 0, sizeof(*r));
        r->source = source;
        COPY(r->date, f[0]);
        COPY(r->kind, f[1]);
        COPY(r->title, f[2]);
        COPY(r->duration, f[3]);
        COPY(r->size, f[4]);
        COPY(r->link, f[5]);
        transfer_key(f[5], r->key, sizeof(r->key));
    }
    if (nrecs + nfresh > MAX_RECS) nfresh = MAX_RECS - nrecs;
    memmove(&recs[at + nfresh], &recs[at], sizeof(Recording) * (nrecs - at));
    memcpy(&recs[at], fresh, sizeof(Recording) * nfresh);
    memcpy(CO.recs, recs, sizeof(Recording) * (nrecs + nfresh));
    CO.nrecs = nrecs + nfresh;
    free(recs);
    free(fresh);
    CO.sources[source].listed = now_s();
    CO.sources[source].loading = false;
}

static void stop_opening(void) {
    if (!op.fetch) CO.opening[0] = '\0';
}

static void got_stream(char *text) {
    char *f[7];
    if (split(text, f, 7) < 7) {
        say("%s", "Webex sent an unexpected answer");
        stop_opening();
        return;
    }
    const char *path = f[0], *src = f[1], *name = f[6];
    bool playable = atoi(f[4]) != 0;
    if (op.fetch) {   // for a transcription: only what the teacher lets everyone download
        bool prevented = atoi(f[2]) != 0;
        Recording *r = find_rec(op.key);
        remember_stream(op.key, path, r && r->title[0] ? r->title : name, prevented);
        char m[512];
        if (prevented) {
            snprintf(m, sizeof(m), "The teacher turned off downloads of \"%s\", so it cannot be transcribed", op.title);
            say("%s", m);
        } else if (!src[0]) {
            snprintf(m, sizeof(m), "Webex offers no file for \"%s\"", op.title);
            say("%s", m);
        } else {
            queue_video(&op, src, path);
        }
        return;
    }
    if (!playable || !src[0]) {
        say("%s", "Webex does not allow playing this recording here");
        stop_opening();
        return;
    }
    StreamReady info = { .replace = op.kind == OP_STREAM && op.replace };   // reconnecting a tab, not reopening
    COPY(info.path, path);
    if (!info.replace) COPY(info.key, CO.opening);
    if (op.kind == OP_PLAY) {
        Recording *r = find_rec(op.key);
        COPY(info.title, r && r->title[0] ? r->title : name);
        StreamEntry *old = find_stream(op.key, NULL);
        remember_stream(op.key, path, info.title, old && old->no_download);
        double dur = 0, t = courses_position(path, &dur);
        info.seconds = op.exact ? op.seconds : t > 5 && (dur <= 0 || t < dur - 15) ? t : 0;   // finished ones start again
    } else {
        StreamEntry *e = find_stream(NULL, path);
        COPY(info.title, e ? e->title : name);
        info.seconds = op.seconds;
    }
    COPY(CO.opening_step, "Buffering");
    if (!opener_start(src, &info)) {
        say("%s", "Cannot start the video");
        stop_opening();
    }
}

static void got_result(int kind, WebState st, char *res) {
    bool ok = st == WEB_DONE, closed = st == WEB_FAILED && res && !strcmp(res, WEB_CANCELLED);
    // Stopped at a sign-in page. Often the session is good and the university was only passing it on:
    // the same again goes through. If not, the window opens
    if (st == WEB_SIGN_IN && !op.may_sign_in) {
        if (!op.retried) {
            op.retried = true;
            op_step();
            return;
        }
        if (!declined && !op.never_ask) {
            op.may_sign_in = true;
            op_step();
            return;
        }
    }
    if (st == WEB_SIGN_IN || closed) {
        CO.need_sign_in = true;
        if (closed) declined = true;
        if (op.kind == OP_COURSES) CO.loading = false;
        if (op.kind == OP_COURSE) {
            CO.course_loading = CO.materials_loading = false;
            for (int i = 0; i < CO.nsources; i++) CO.sources[i].loading = false;
        }
        if (op.kind == OP_PLAY || op.kind == OP_STREAM) {
            stop_opening();
            if (!op.replace) say("%s", op.fetch ? "Sign in to transcribe recordings" : "Sign in to play recordings");
            if (op.fetch) nfetches = 0;   // the others would ask again, one after the other
        }
        op_end();
        return;
    }
    if (ok) CO.need_sign_in = declined = op.retried = false;
    switch (kind) {
    case T_COURSES:
        CO.loading = false;
        if (ok) {
            char path[2100];
            cache_path(path, sizeof(path), "courses.tsv");
            write_file(path, res);
            parse_courses(res);
            CO.signed_in = true;
        } else {
            snprintf(CO.error, sizeof(CO.error), "%s", res && res[0] ? res : "WeBeep did not answer");
        }
        op_end();
        break;
    case T_SOURCES:
        if (!ok) {
            snprintf(CO.course_error, sizeof(CO.course_error), "%s", res && res[0] ? res : "WeBeep did not answer");
            CO.course_loading = false;
            op_end();
            break;
        }
        got_sources(res);
        save_course();
        op.listed_sources = true;
        op.source = 0;
        op_step();
        break;
    case T_MATERIALS:
        CO.materials_loading = false;
        if (ok) {
            got_materials(res);
            save_course();
        } else {
            snprintf(CO.course_error, sizeof(CO.course_error), "%s", res && res[0] ? res : "WeBeep did not answer");
            op.incomplete = true;
        }
        op.listed_materials = true;   // the recordings are still worth reading
        op_step();
        break;
    case T_RECMAN:
        if (op.kind == OP_COURSE) {
            if (ok) got_recman(op.source, res);
            else {
                CO.sources[op.source].loading = false;
                CO.sources[op.source].failed = true;
                snprintf(CO.course_error, sizeof(CO.course_error), "%s", res && res[0] ? res : "RecMan did not answer");
                op.incomplete = true;
            }
            save_course();
            op.source++;
            op_step();
        } else if (op.kind == OP_PLAY) {
            if (!ok) {
                CO.sources[op.source].loading = false;
                say("RecMan: %s", res && res[0] ? res : "no answer");
                stop_opening();
                op_end();
                break;
            }
            got_recman(op.source, res);
            save_course();
            Recording *r = find_rec(op.key);
            if (!r) {
                say("%s", "The recording is no longer listed");
                stop_opening();
                op_end();
                break;
            }
            start_stream(r->link);
        }
        break;
    case T_STREAM:
        if (ok) {
            web_blank();   // nothing keeps running in the hidden page
            got_stream(res);
            op_end();
        } else if (op.kind == OP_PLAY && op.from_cache) {   // the remembered page is gone: from the list again
            forget_stream(op.key);
            op.from_cache = false;
            op_step();
        } else {
            if (op.replace) CO.need_sign_in = false;
            else say("Webex: %s", res && res[0] ? res : "no answer");
            stop_opening();
            op_end();
        }
        break;
    }
}

/* ================================================================ materials */

#define MAX_DOWNLOADS 256
#define PARALLEL 3

typedef struct {
    char path[2048];
    char url[LINK_LEN];
    int handle;              // 0 while queued, DONE_WAITING once complete but not handed over yet
    double progress;
    int then;
    char course[256];
    int page;                // THEN_OPEN of a PDF: the page to show, -1 none
    double seconds;          // ...of a video: where it starts, -1 none
    bool audio;              // the sound of a stream into a WAV, not a download
    bool signed_in;          // it met a sign-in page and was tried again after signing in
    bool slides;             // a PDF fetched only because a recording is to be transcribed
    AudioJob *job;
    char link[1024];         // audio: the Webex page the notes link to (written next to the WAV)
} Download;

#define DONE_WAITING -3
#define AUDIO_RUNNING -4
#define NEEDS_SIGN_IN -5     // until the user is signed in to WeBeep again

static Download downloads[MAX_DOWNLOADS];
static int ndownloads;
static char ready_path[2048], ready_course[256];
static int ready_then, ready_page = -1;
static double ready_seconds = -1;

static void safe_name(const char *in, char *out, int outlen) {   // one path component
    snprintf(out, outlen, "%s", in);
    for (char *p = out; *p; p++) if (*p == '/' || *p == ':' || *p == '\\') *p = '-';
    while (out[0] == '.') memmove(out, out + 1, strlen(out));
    if (!out[0]) snprintf(out, outlen, "untitled");
}

static void course_dir_of(const char *name, char *out, int outlen) {
    const char *env = getenv("ELECTRA_MATERIALS_DIR"), *home = getenv("HOME");
    char root[2048], course[256];
    if (env && env[0]) snprintf(root, sizeof(root), "%s", env);
    else snprintf(root, sizeof(root), "%s/Documents/eLecTra", home ? home : ".");
    safe_name(name && name[0] ? name : "Course", course, sizeof(course));
    snprintf(out, outlen, "%s/%s", root, course);
}

void courses_course_dir(char *out, int outlen) {
    course_dir_of(CO.open >= 0 ? CO.courses[CO.open].name : NULL, out, outlen);
}

void courses_notes_dir(const char *course, char *out, int outlen) {
    char dir[2048];
    course_dir_of(course, dir, sizeof(dir));
    snprintf(out, outlen, "%s/Notes", dir);
}

void courses_temp_dir(char *out, int outlen) {
    const char *t = getenv("TMPDIR");
    char root[2048];
    snprintf(root, sizeof(root), "%s", t && t[0] ? t : "/tmp");
    size_t n = strlen(root);
    while (n > 1 && root[n - 1] == '/') root[--n] = '\0';
    snprintf(out, outlen, "%s/eLecTra-%d", root, (int)getuid());
}

bool courses_is_temp(const char *path) {
    char t[2048];
    courses_temp_dir(t, sizeof(t));
    // macOS's /var is a link to /private/var, and paths come both ways
    const char *dir = !strncmp(t, "/private/", 9) ? t + 8 : t;
    if (!strncmp(path, "/private/", 9)) path += 8;
    size_t n = strlen(dir);
    return !strncmp(path, dir, n) && (path[n] == '/' || !path[n]);
}

void courses_slides_dir(const char *course, char *out, int outlen) {
    if (!CFG.stream_documents) {
        course_dir_of(course, out, outlen);
        return;
    }
    char t[2048], name[256];
    courses_temp_dir(t, sizeof(t));
    safe_name(course && course[0] ? course : "Course", name, sizeof(name));
    snprintf(out, outlen, "%s/slides/%s", t, name);
}

static void material_path_in(const char *dir, const CourseFile *m, char *out, int outlen) {
    char folder[160], file[300];
    safe_name(m->file[0] ? m->file : m->name, file, sizeof(file));
    if (m->folder[0]) {
        safe_name(m->folder, folder, sizeof(folder));
        snprintf(out, outlen, "%s/%s/%s", dir, folder, file);
    } else {
        snprintf(out, outlen, "%s/%s", dir, file);
    }
}

void courses_material_path(const CourseFile *m, char *out, int outlen) {
    char dir[2048];
    courses_course_dir(dir, sizeof(dir));
    material_path_in(dir, m, out, outlen);
}

static Download *find_download(const char *path) {
    for (int i = 0; i < ndownloads; i++) if (!strcmp(downloads[i].path, path)) return &downloads[i];
    return NULL;
}

int courses_material_state(const CourseFile *m, double *progress) {
    if (!m->file[0]) return MAT_REMOTE;
    char path[2048];
    courses_material_path(m, path, sizeof(path));
    Download *d = find_download(path);
    if (d) {
        if (progress) *progress = d->progress;
        return d->handle ? MAT_DOWNLOADING : MAT_QUEUED;
    }
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) ? MAT_LOCAL : MAT_REMOTE;
}

static Download *queue_to(const char *path, const char *url, int then, const char *course) {
    Download *d = find_download(path);
    if (d) {
        if (then != THEN_NOTHING) d->then = then;
        return d;
    }
    if (ndownloads == MAX_DOWNLOADS) return NULL;
    d = &downloads[ndownloads++];
    memset(d, 0, sizeof(*d));
    COPY(d->path, path);
    COPY(d->url, url);
    COPY(d->course, course ? course : "");
    d->progress = -1;
    d->then = then;
    d->page = -1;
    d->seconds = -1;
    return d;
}

static void queue_download(const CourseFile *m, int then) {
    char path[2048];
    courses_material_path(m, path, sizeof(path));
    queue_to(path, m->url, then, CO.open >= 0 ? CO.courses[CO.open].name : "");
}

// The temporary WAV of a streamed recording: <temp>/audio/<the file name its video would have>.wav
static void audio_path(const Recording *r, char *out, int outlen) {
    char video[2048], t[2048];
    courses_recording_path(r, video, sizeof(video));
    courses_temp_dir(t, sizeof(t));
    const char *base = strrchr(video, '/');
    base = base ? base + 1 : video;
    snprintf(out, outlen, "%s/audio/%.*s.wav", t, (int)(strlen(base) - 4), base);
}

static void queue_video(const Op *f, const char *url, const char *webex_page) {
    Download *d = queue_to(f->dest, url, THEN_TRANSCRIBE, f->course);
    if (!d) return;
    d->audio = f->audio;
    COPY(d->link, webex_page);
}

void courses_material_get(const CourseFile *m, int then) {
    if (!m->file[0]) {   // a web page: the browser shows it
        COPY(ready_path, m->url);
        ready_then = THEN_OPEN;
        ready_course[0] = '\0';
        return;
    }
    if (courses_material_state(m, NULL) == MAT_LOCAL) {
        if (then == THEN_NOTHING) return;
        courses_material_path(m, ready_path, sizeof(ready_path));
        ready_then = then;
        COPY(ready_course, CO.open >= 0 ? CO.courses[CO.open].name : "");
        return;
    }
    queue_download(m, then);
}

void courses_download_all(void) {
    for (int i = 0; i < CO.nmaterials; i++)
        if (CO.materials[i].file[0] && courses_material_state(&CO.materials[i], NULL) == MAT_REMOTE) queue_download(&CO.materials[i], THEN_NOTHING);
}

static bool is_pdf_name(const char *name) {
    size_t n = strlen(name);
    return n > 4 && !strcasecmp(name + n - 4, ".pdf");
}

static bool file_exists(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

static void mkdir_p(const char *path) {   // the folders of a file's path
    char dir[2048];
    COPY(dir, path);
    for (char *p = dir + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        mkdir(dir, 0755);
        *p = '/';
    }
}

// A WeBeep file's address as notes link to it (forcedownload would save it instead of showing it)
static void link_of(const char *url, char *out, int outlen) {
    snprintf(out, outlen, "%s", url);
    char *q = strstr(out, "?forcedownload=1");
    if (q && !q[16]) *q = '\0';
}

/* ---- which PDFs are slides */

// slides-<course id>.tsv: "+\t<folder>/<file>" or "-\t...", what the user chose against the guess.
// The user's, like the playing positions: kept on sign-out.
typedef struct { char key[460]; bool use; } SlideChoice;
static SlideChoice choices[MAX_MATERIALS];
static int nchoices;

static void choices_file(char *out, int outlen) {
    char name[64];
    snprintf(name, sizeof(name), "slides-%d.tsv", CO.courses[CO.open].id);
    cache_path(out, outlen, name);
}

static void load_choices(void) {
    nchoices = 0;
    if (CO.open < 0) return;
    char path[2100];
    choices_file(path, sizeof(path));
    char *text = read_file(path), *save = NULL;
    for (char *line = text ? strtok_r(text, "\n", &save) : NULL; line; line = strtok_r(NULL, "\n", &save)) {
        char *f[2];
        if (split(line, f, 2) != 2 || nchoices == MAX_MATERIALS) continue;
        COPY(choices[nchoices].key, f[1]);
        choices[nchoices++].use = f[0][0] == '+';
    }
    free(text);
}

static void choice_key(const CourseFile *m, char *out, int outlen) {
    snprintf(out, outlen, "%s/%s", m->folder, m->file);
}

// Whole words (or, ending in *, their beginning), in lower case
static bool has_word(const char *text, const char *const *words) {
    char w[128];
    int n = 0;
    for (const char *p = text;; p++) {
        if (*p && isalpha((unsigned char)*p)) {
            if (n < (int)sizeof(w) - 1) w[n++] = (char)tolower((unsigned char)*p);
            continue;
        }
        w[n] = '\0';
        for (int i = 0; n && words[i]; i++) {
            size_t len = strlen(words[i]);
            bool prefix = words[i][len - 1] == '*';
            if (prefix ? !strncmp(w, words[i], len - 1) : !strcmp(w, words[i])) return true;
        }
        n = 0;
        if (!*p) return false;
    }
}

bool courses_looks_like_slides(const char *section, const char *folder, const char *name) {
    static const char *const not_slides[] = { "exam", "exams", "examination*", "midterm*", "esam*", "temaesam*", "temi", "tde", "appell*",
        "prova", "prove", "solutions", "soluzioni", "calendar", "calendario", "schedule", "grades", "voti", "esiti", "syllabus", NULL };
    return !has_word(section, not_slides) && !has_word(folder, not_slides) && !has_word(name, not_slides);
}

bool courses_is_slides(const CourseFile *m) {
    if (!is_pdf_name(m->file)) return false;
    char key[460];
    choice_key(m, key, sizeof(key));
    for (int i = 0; i < nchoices; i++) if (!strcmp(choices[i].key, key)) return choices[i].use;
    return courses_looks_like_slides(m->section, m->folder, m->name) && courses_looks_like_slides("", "", m->file);
}

// The slides folder's list of what is not slides, for electra
static void write_ignore(const char *root) {
    size_t cap = (size_t)CO.nmaterials * 600 + 200, len;
    char *text = malloc(cap);
    if (!text) return;
    len = (size_t)snprintf(text, cap, "# PDFs that are not slides, as chosen in eLecTra (Materials)\n");
    for (int i = 0; i < CO.nmaterials; i++) {
        const CourseFile *m = &CO.materials[i];
        if (!is_pdf_name(m->file) || courses_is_slides(m)) continue;
        char path[2048];
        material_path_in(root, m, path, sizeof(path));
        len += (size_t)snprintf(text + len, cap - len, "%s\n", path + strlen(root) + 1);
    }
    char file[2100];
    snprintf(file, sizeof(file), "%s/.slides_ignore", root);
    mkdir_p(file);
    char *was = read_file(file);
    if (!was || strcmp(was, text) != 0) write_file(file, text);
    free(was);
    free(text);
}

void courses_use_as_slides(const CourseFile *m, bool use) {
    if (CO.open < 0 || !is_pdf_name(m->file) || courses_is_slides(m) == use) return;
    char key[460];
    choice_key(m, key, sizeof(key));
    int at = 0;
    while (at < nchoices && strcmp(choices[at].key, key) != 0) at++;
    if (at == MAX_MATERIALS) return;
    if (at == nchoices) nchoices++;
    COPY(choices[at].key, key);
    choices[at].use = use;
    char path[2100], root[2048];
    ensure_cache_dir();
    choices_file(path, sizeof(path));
    FILE *f = fopen(path, "w");
    if (f) {
        for (int i = 0; i < nchoices; i++) fprintf(f, "%c\t%s\n", choices[i].use ? '+' : '-', choices[i].key);
        fclose(f);
    }
    courses_slides_dir(CO.courses[CO.open].name, root, sizeof(root));
    struct stat st;
    if (stat(root, &st) == 0) write_ignore(root);   // else when the slides are fetched
}

static bool for_transcribing;   // set while a recording asks for them

void courses_fetch_slides(void) {
    if (CO.open < 0) return;
    const char *course = CO.courses[CO.open].name;
    char root[2048];
    courses_slides_dir(course, root, sizeof(root));
    size_t cap = (size_t)CO.nmaterials * 1500 + 1, len = 0;
    char *links = malloc(cap);
    if (links) links[0] = '\0';
    for (int i = 0; i < CO.nmaterials; i++) {
        const CourseFile *m = &CO.materials[i];
        if (!is_pdf_name(m->file)) continue;
        char path[2048], url[LINK_LEN];
        material_path_in(root, m, path, sizeof(path));
        if (!courses_is_slides(m)) continue;
        if (!file_exists(path) && !find_download(path)) {
            Download *d = queue_to(path, m->url, THEN_NOTHING, course);
            if (d) d->slides = for_transcribing;
        }
        link_of(m->url, url, sizeof(url));
        if (links) len += snprintf(links + len, cap - len, "%s\t%s\n", path + strlen(root) + 1, url);
    }
    if (CFG.stream_documents && links) {   // the notes link to WeBeep, not to these temporary copies
        char file[2100];
        snprintf(file, sizeof(file), "%s/.links.tsv", root);
        mkdir_p(file);
        write_file(file, links);
    }
    free(links);
    if (CO.nmaterials) write_ignore(root);
}

void courses_open_document(const char *url, int page, double seconds) {
    char t[2048], name[300], path[2400];
    courses_temp_dir(t, sizeof(t));
    const char *last = strrchr(url, '/');
    char raw[300];
    snprintf(raw, sizeof(raw), "%s", last ? last + 1 : "document.pdf");
    raw[strcspn(raw, "?#")] = '\0';
    char decoded[300];
    int k = 0;
    for (const char *p = raw; *p && k < (int)sizeof(decoded) - 1; p++) {
        if (p[0] == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
            char hex[3] = { p[1], p[2], 0 };
            decoded[k++] = (char)strtol(hex, NULL, 16);
            p += 2;
        } else {
            decoded[k++] = *p;
        }
    }
    decoded[k] = '\0';
    safe_name(decoded, name, sizeof(name));
    unsigned h = 5381;   // files of different courses may share a name
    for (const char *p = url; *p && *p != '#'; p++) h = h * 33 + (unsigned char)*p;
    snprintf(path, sizeof(path), "%s/documents/%08x/%s", t, h, name);
    if (file_exists(path)) {
        if (ready_path[0]) return;
        COPY(ready_path, path);
        ready_then = THEN_OPEN;
        ready_page = page;
        ready_seconds = seconds;
        ready_course[0] = '\0';
        return;
    }
    Download *d = queue_to(path, url, THEN_OPEN, "");
    if (d) d->page = page;
    if (d) d->seconds = seconds;
}

void courses_forget_temp(const char *path) {
    if (!courses_is_temp(path)) return;
    remove(path);
    char side[2100];
    snprintf(side, sizeof(side), "%s", path);
    char *dot = strrchr(side, '.');
    if (dot && !strchr(dot, '/')) {
        strcpy(dot, ".url");
        remove(side);
    }
}

static int rm_entry(const char *p, const struct stat *st, int flag, struct FTW *ftw) {
    (void)st; (void)flag; (void)ftw;
    remove(p);
    return 0;
}

bool courses_has_pdfs(const char *dir) {
    DIR *d = opendir(dir);
    if (!d) return false;
    bool found = false;
    struct dirent *e;
    while (!found && (e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char p[4096];
        snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(p, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) found = courses_has_pdfs(p);
        else found = S_ISREG(st.st_mode) && is_pdf_name(e->d_name);
    }
    closedir(d);
    return found;
}

int courses_downloads_active(void) {
    int n = 0;
    for (int i = 0; i < ndownloads; i++) n += downloads[i].handle != DONE_WAITING;
    return n;
}

// "<course folder>/Recordings/2026-11-19 Lecture 9 - Transfer Learning.mp4"
/* ================================================================ notes made from recordings */

// notes.tsv: "<recording file name>\t<notes PDF>", a line per transcription, oldest first. The
// user's, like the playing positions: kept on sign-out.
typedef struct { char base[400]; char pdf[2048]; } NoteEntry;
static NoteEntry *notes;
static int nnotes, notes_cap;

static void add_note(const char *base, const char *pdf) {
    if (nnotes == notes_cap) {
        int cap = notes_cap ? notes_cap * 2 : 64;
        NoteEntry *grown = realloc(notes, sizeof(NoteEntry) * cap);
        if (!grown) return;
        notes = grown;
        notes_cap = cap;
    }
    COPY(notes[nnotes].base, base);
    COPY(notes[nnotes].pdf, pdf);
    nnotes++;
}

static void load_notes(void) {
    char path[2100];
    cache_path(path, sizeof(path), "notes.tsv");
    char *text = read_file(path), *save = NULL;
    nnotes = 0;
    for (char *line = text ? strtok_r(text, "\n", &save) : NULL; line; line = strtok_r(NULL, "\n", &save)) {
        char *f[2];
        if (split(line, f, 2) == 2 && f[0][0] && f[1][0]) add_note(f[0], f[1]);
    }
    free(text);
}

// A file name without its folder and extension
static void base_of(const char *path, char *out, int outlen) {
    const char *b = strrchr(path, '/');
    b = b ? b + 1 : path;
    const char *dot = strrchr(b, '.');
    snprintf(out, outlen, "%.*s", dot && dot != b ? (int)(dot - b) : (int)strlen(b), b);
}

void courses_note_made(const char *video, const char *pdf) {
    char base[400], real[PATH_MAX];
    base_of(video, base, sizeof(base));
    if (!realpath(pdf, real) || strchr(base, '\t') || strchr(real, '\t') || strchr(real, '\n')) return;
    for (int i = 0; i < nnotes; i++) if (!strcmp(notes[i].base, base) && !strcmp(notes[i].pdf, real)) return;
    add_note(base, real);
    char path[2100];
    ensure_cache_dir();
    cache_path(path, sizeof(path), "notes.tsv");
    FILE *f = fopen(path, "a");
    if (!f) return;
    fprintf(f, "%s\t%s\n", base, real);
    fclose(f);
}

/* ================================================================ documents made from several lectures */

// documents.tsv: "<course>\t<PDF>", wherever they were written. The user's: kept on sign-out.
void courses_document_made(const char *course, const char *pdf) {
    char real[PATH_MAX], path[2100];
    if (!realpath(pdf, real) || strpbrk(course, "\t\n") || strpbrk(real, "\t\n")) return;
    ensure_cache_dir();
    cache_path(path, sizeof(path), "documents.tsv");
    char *text = read_file(path), *save = NULL;
    bool there = false;
    for (char *line = text ? strtok_r(text, "\n", &save) : NULL; line; line = strtok_r(NULL, "\n", &save)) {
        char *f[2];
        there |= split(line, f, 2) == 2 && !strcmp(f[0], course) && !strcmp(f[1], real);
    }
    free(text);
    FILE *f = there ? NULL : fopen(path, "a");
    if (!f) return;
    fprintf(f, "%s\t%s\n", course, real);
    fclose(f);
}

static bool read_document(const char *pdf, CourseDocument *d) {
    struct stat st;
    const char *slash = strrchr(pdf, '/');
    if (!slash || stat(pdf, &st) != 0 || !S_ISREG(st.st_mode)) return false;
    memset(d, 0, sizeof(*d));
    COPY(d->pdf, pdf);
    base_of(pdf, d->name, sizeof(d->name));
    d->made = (long long)st.st_mtime;
    if (strlen(slash) > 4) snprintf(d->name, sizeof(d->name), "%.*s", (int)strlen(slash + 1) - 4, slash + 1);   // a name may hold dots
    snprintf(d->outline, sizeof(d->outline), "%.*s/generated/books/%s/outline.txt", (int)(slash - pdf), pdf, d->name);
    char *text = read_file(d->outline), *save = NULL;
    if (!text) return false;
    for (char *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        if (!strncmp(line, "chapter ", 8)) d->nchapters++;
        else if (!strncmp(line, "lecture ", 8)) {
            const char *p = strchr(line + 8, ' ');
            if (p && d->nlectures < MAX_DOC_LECTURES) base_of(p + 1, d->lectures[d->nlectures], sizeof(d->lectures[0]));
            if (p) d->nlectures++;
        }
    }
    if (d->nlectures > MAX_DOC_LECTURES) d->nlectures = MAX_DOC_LECTURES;
    free(text);
    return true;
}

static int add_document(CourseDocument *out, int n, int max, const char *pdf) {
    char real[PATH_MAX];
    if (n == max || !realpath(pdf, real)) return n;
    for (int i = 0; i < n; i++) if (!strcmp(out[i].pdf, real)) return n;
    return n + read_document(real, &out[n]);
}

static int newer_document(const void *a, const void *b) {
    long long x = ((const CourseDocument *)a)->made, y = ((const CourseDocument *)b)->made;
    return x < y ? 1 : x > y ? -1 : 0;
}

int courses_documents(const char *course, CourseDocument *out, int max) {
    int n = 0;
    char notes_dir[2048], dir[2200], path[2600];
    courses_notes_dir(course, notes_dir, sizeof(notes_dir));   // those in the course's folder, also from the command line
    snprintf(dir, sizeof(dir), "%s/generated/books", notes_dir);
    DIR *d = opendir(dir);
    for (struct dirent *e; d && (e = readdir(d));) {
        if (e->d_name[0] == '.') continue;
        snprintf(path, sizeof(path), "%s/%s.pdf", notes_dir, e->d_name);
        n = add_document(out, n, max, path);
    }
    if (d) closedir(d);
    cache_path(path, sizeof(path), "documents.tsv");
    char *text = read_file(path), *save = NULL;
    for (char *line = text ? strtok_r(text, "\n", &save) : NULL; line; line = strtok_r(NULL, "\n", &save)) {
        char *f[2];
        if (split(line, f, 2) == 2 && !strcmp(f[0], course)) n = add_document(out, n, max, f[1]);
    }
    free(text);
    qsort(out, (size_t)n, sizeof(*out), newer_document);
    return n;
}

/* ================================================================ deleting a downloaded recording */

// removed.tsv: "<deleted recording file>\t<its Webex playback page>", so that the notes' links to the
// file open the recording on Webex instead. The user's, like notes.tsv: kept on sign-out.
bool courses_stream_for_file(const char *file, char *out, int outlen) {
    char path[2100];
    cache_path(path, sizeof(path), "removed.tsv");
    char *text = read_file(path), *save = NULL;
    bool found = false;
    for (char *line = text ? strtok_r(text, "\n", &save) : NULL; line; line = strtok_r(NULL, "\n", &save)) {
        char *f[2];
        if (split(line, f, 2) == 2 && !strcmp(f[0], file) && f[1][0]) {
            snprintf(out, outlen, "%s", f[1]);   // the last line wins
            found = true;
        }
    }
    free(text);
    return found;
}

bool courses_delete_recording(const Recording *r, char *err, int errlen) {
    char video[2048];
    courses_recording_path(r, video, sizeof(video));
    if (!file_exists(video)) {
        snprintf(err, errlen, "it is not in the course folder");
        return false;
    }
    int st = courses_recording_state(r, NULL);
    if (st == REC_QUEUED || st == REC_DOWNLOADING || st == REC_PREPARING) {
        snprintf(err, errlen, "it is being downloaded");
        return false;
    }
    // test runs delete for good: their fixtures must not pile up in the user's Trash
    if (fake_dir ? remove(video) != 0 : !plat_trash(video, err, errlen)) {
        if (fake_dir) snprintf(err, errlen, "it could not be removed");
        return false;
    }
    const char *stream = courses_stream_of(r);
    if (stream && !strchr(video, '\t') && !strchr(video, '\n')) {
        char path[2100];
        ensure_cache_dir();
        cache_path(path, sizeof(path), "removed.tsv");
        FILE *f = fopen(path, "a");
        if (f) {
            fprintf(f, "%s\t%s\n", video, stream);
            fclose(f);
        }
    }
    return true;
}

void courses_recording_base(const Recording *r, char *out, int outlen) {
    char video[2048];
    courses_recording_path(r, video, sizeof(video));
    base_of(video, out, outlen);
}

int courses_notes_of(const Recording *r, char (*out)[2048], int max) {
    char base[400], dir[2048], cand[2448];
    courses_recording_base(r, base, sizeof(base));
    int n = 0;
    for (int i = nnotes - 1; i >= 0 && n < max; i--) {   // the latest first
        if (strcmp(notes[i].base, base) != 0 || !file_exists(notes[i].pdf)) continue;
        bool dup = false;
        for (int k = 0; k < n && !dup; k++) dup = !strcmp(out[k], notes[i].pdf);
        if (!dup) snprintf(out[n++], 2048, "%s", notes[i].pdf);
    }
    // where a transcription from the Courses view writes by default (notes made before this list)
    courses_course_dir(dir, sizeof(dir));
    snprintf(cand, sizeof(cand), "%s/Notes/%s.pdf", dir, base);
    char real[PATH_MAX];
    if (n < max && realpath(cand, real)) {
        bool dup = false;
        for (int k = 0; k < n && !dup; k++) dup = !strcmp(out[k], real);
        if (!dup) snprintf(out[n++], 2048, "%s", real);
    }
    return n;
}

static void recording_path_in(const char *dir, const Recording *r, char *out, int outlen) {
    char name[400], file[400];
    int day, mon, year;
    if (sscanf(r->date, "%d/%d/%d", &day, &mon, &year) == 3)
        snprintf(name, sizeof(name), "%04d-%02d-%02d %s", year, mon, day, r->title[0] ? r->title : "Recording");
    else
        snprintf(name, sizeof(name), "%s", r->title[0] ? r->title : r->key);
    for (char *c; (c = strstr(name, ": "));) {   // "Lecture 9: Transfer" -> "Lecture 9 - Transfer"
        memmove(c + 3, c + 2, strlen(c + 2) + 1);
        memcpy(c, " - ", 3);
    }
    safe_name(name, file, sizeof(file));
    snprintf(out, outlen, "%s/Recordings/%s.mp4", dir, file);
}

void courses_recording_path(const Recording *r, char *out, int outlen) {
    char dir[2048];
    courses_course_dir(dir, sizeof(dir));
    recording_path_in(dir, r, out, outlen);
}

static bool fetch_waiting(const char *key) {
    if (op.kind == OP_PLAY && op.fetch && !strcmp(op.key, key)) return true;
    for (int i = 0; i < nfetches; i++) if (!strcmp(fetches[i].key, key)) return true;
    return false;
}

static void target_of(const Recording *r, bool audio, char *out, int outlen) {
    if (audio) audio_path(r, out, outlen);
    else courses_recording_path(r, out, outlen);
}

int courses_recording_state(const Recording *r, double *progress) {
    char path[2048];
    target_of(r, CFG.stream_recordings, path, sizeof(path));
    Download *d = find_download(path);
    if (d) {
        if (progress) *progress = d->progress;
        return d->handle == DONE_WAITING ? REC_LOCAL : d->handle ? REC_DOWNLOADING : REC_QUEUED;
    }
    if (fetch_waiting(r->key)) return REC_PREPARING;
    if (file_exists(path)) return REC_LOCAL;
    StreamEntry *e = find_stream(r->key, NULL);
    return e && e->no_download ? REC_NO_DOWNLOAD : REC_REMOTE;
}

void courses_transcribe(const Recording *r) {
    int st = courses_recording_state(r, NULL);
    if (st == REC_PREPARING || st == REC_QUEUED || st == REC_DOWNLOADING) return;
    for_transcribing = true;
    courses_fetch_slides();   // the slides of the lecture are among them
    for_transcribing = false;
    bool audio = CFG.stream_recordings;
    if (st == REC_LOCAL) {
        char path[2048];
        target_of(r, audio, path, sizeof(path));
        Download *d = queue_to(path, "", THEN_TRANSCRIBE, CO.courses[CO.open].name);
        if (d) d->handle = DONE_WAITING;   // handed over after the slides
        return;
    }
    Op o = { .kind = OP_PLAY, .may_sign_in = true, .source = -1, .fetch = true, .audio = audio };
    COPY(o.key, r->key);
    COPY(o.title, r->title);
    COPY(o.course, CO.courses[CO.open].name);
    target_of(r, audio, o.dest, sizeof(o.dest));
    if (op.kind == OP_NONE) {
        op = o;
        op_step();
    } else if (nfetches < MAX_FETCHES) {
        fetches[nfetches++] = o;
    }
}

/* ---- stopping */

static void drop_download(int i) {
    Download *d = &downloads[i];
    if (d->handle > 0) web_download_cancel(d->handle);
    audiox_free(d->job);   // its partial file goes too
    memmove(d, d + 1, sizeof(*d) * (size_t)(ndownloads - i - 1));
    ndownloads--;
}

static bool stop_file(const char *path) {
    for (int i = 0; i < ndownloads; i++) {
        if (strcmp(downloads[i].path, path) != 0 || downloads[i].handle == DONE_WAITING) continue;
        drop_download(i);
        return true;
    }
    return false;
}

void courses_stop_material(const CourseFile *m) {
    char path[2048];
    courses_material_path(m, path, sizeof(path));
    stop_file(path);
}

// The slides that only a transcription wanted, when no recording is left that wants them
static void stop_unwanted_slides(const char *course) {
    for (int i = 0; i < nfetches; i++) if (!strcmp(fetches[i].course, course)) return;
    if (op.kind == OP_PLAY && op.fetch && !strcmp(op.course, course)) return;
    for (int i = 0; i < ndownloads; i++) if (downloads[i].then == THEN_TRANSCRIBE && !strcmp(downloads[i].course, course)) return;
    for (int i = ndownloads - 1; i >= 0; i--)
        if (downloads[i].slides && downloads[i].then == THEN_NOTHING && !strcmp(downloads[i].course, course)) drop_download(i);
}

void courses_stop_transcribe(const Recording *r) {
    char course[256];
    COPY(course, CO.open >= 0 ? CO.courses[CO.open].name : "");
    for (int i = nfetches - 1; i >= 0; i--) {
        if (strcmp(fetches[i].key, r->key) != 0) continue;
        memmove(&fetches[i], &fetches[i + 1], sizeof(Op) * (size_t)(nfetches - i - 1));
        nfetches--;
    }
    if (op.kind == OP_PLAY && op.fetch && !strcmp(op.key, r->key)) {
        task_cancel();
        op_end();
    }
    char path[2048];   // recordings may have been set to stream or to download when it was asked for
    target_of(r, true, path, sizeof(path));
    stop_file(path);
    target_of(r, false, path, sizeof(path));
    stop_file(path);
    stop_unwanted_slides(course);
}

int courses_busy(const char *course) {
    int n = op.kind == OP_PLAY && op.fetch && !strcmp(op.course, course);
    for (int i = 0; i < nfetches; i++) n += !strcmp(fetches[i].course, course);
    for (int i = 0; i < ndownloads; i++) n += downloads[i].handle != DONE_WAITING && !strcmp(downloads[i].course, course);
    return n;
}

int courses_stop_all(const char *course) {
    int recordings = 0;
    for (int i = nfetches - 1; i >= 0; i--) {
        if (strcmp(fetches[i].course, course) != 0) continue;
        memmove(&fetches[i], &fetches[i + 1], sizeof(Op) * (size_t)(nfetches - i - 1));
        nfetches--;
        recordings++;
    }
    if (op.kind == OP_PLAY && op.fetch && !strcmp(op.course, course)) {
        task_cancel();
        op_end();
        recordings++;
    }
    for (int i = ndownloads - 1; i >= 0; i--) {
        if (downloads[i].handle == DONE_WAITING || strcmp(downloads[i].course, course) != 0) continue;
        recordings += downloads[i].then == THEN_TRANSCRIBE;
        drop_download(i);
    }
    return recordings;
}

int courses_transcribe_pending(void) {
    int n = nfetches + (op.kind == OP_PLAY && op.fetch) + (ready_path[0] && ready_then == THEN_TRANSCRIBE);
    for (int i = 0; i < ndownloads; i++) n += downloads[i].then == THEN_TRANSCRIBE;
    return n;
}

static bool copy_file(const char *from, const char *to) {
    char dir[2048];
    COPY(dir, to);
    for (char *p = dir + 1; *p; p++) {   // like mkdir -p of the folder
        if (*p != '/') continue;
        *p = '\0';
        mkdir(dir, 0755);
        *p = '/';
    }
    FILE *in = fopen(from, "rb"), *out = in ? fopen(to, "wb") : NULL;
    char buf[65536];
    size_t n;
    bool ok = in && out;
    while (ok && (n = fread(buf, 1, sizeof(buf), in)) > 0) ok = fwrite(buf, 1, n, out) == n;
    if (in) fclose(in);
    if (out) fclose(out);
    return ok;
}

// A recording waits for its course's slides, so the transcription finds them all
static bool slides_pending(const char *course) {
    for (int i = 0; i < ndownloads; i++)
        if (downloads[i].then == THEN_NOTHING && downloads[i].handle != DONE_WAITING && !strcmp(downloads[i].course, course)) return true;
    return false;
}

// Files WeBeep answered with a sign-in page: the course list is asked for, which signs in, and then they go on
static void sign_in_for_downloads(void) {
    static bool asked;
    bool any = false;
    for (int i = 0; i < ndownloads; i++) any |= downloads[i].handle == NEEDS_SIGN_IN;
    if (!any) {
        asked = false;
        return;
    }
    if (op.kind != OP_NONE) return;   // whatever is asked for now comes first (and may sign in itself)
    if (!asked) {
        asked = true;
        op_start((Op){ .kind = OP_COURSES, .may_sign_in = !declined });
        return;
    }
    asked = false;
    for (int i = 0; i < ndownloads; i++) {
        Download *d = &downloads[i];
        if (d->handle != NEEDS_SIGN_IN) continue;
        d->handle = CO.need_sign_in ? -2 : 0;   // the window was closed: it fails; else from the start
        d->progress = -1;
    }
}

static void poll_downloads(void) {
    sign_in_for_downloads();
    int running = 0;
    for (int i = 0; i < ndownloads; i++) running += downloads[i].handle != 0 && downloads[i].handle != DONE_WAITING && downloads[i].handle != NEEDS_SIGN_IN;
    for (int i = 0; i < ndownloads; i++) {
        Download *d = &downloads[i];
        if (d->handle == DONE_WAITING) {   // complete: handed over when the slot is free
            if (ready_path[0] || (d->then == THEN_TRANSCRIBE && slides_pending(d->course))) continue;
            COPY(ready_path, d->path);
            COPY(ready_course, d->course);
            ready_then = d->then;
            ready_page = d->page;
            ready_seconds = d->seconds;
            memmove(d, d + 1, sizeof(*d) * (ndownloads - i - 1));
            ndownloads--;
            i--;
            continue;
        }
        if (!d->handle) {
            if (running >= PARALLEL) continue;
            if (d->audio) {   // the sound of the stream (or, for the fixtures, of a local file)
                mkdir_p(d->path);
                d->job = audiox_start(d->url, d->path);
                d->handle = d->job ? AUDIO_RUNNING : -2;
            } else if (fake_dir) {
                d->handle = -1;
            } else if (!(d->handle = web_download(d->url, d->path))) {
                d->handle = -2;   // reported below
            }
            running++;
        }
        WebState st;
        char msg[256] = "";
        if (d->handle == NEEDS_SIGN_IN) continue;
        if (d->handle == AUDIO_RUNNING) {
            int r = audiox_poll(d->job, &d->progress, msg, sizeof(msg));
            st = r == 0 ? WEB_BUSY : r > 0 ? WEB_DONE : WEB_FAILED;
            if (st != WEB_BUSY) {
                audiox_free(d->job);
                d->job = NULL;
            }
            if (st == WEB_DONE) {   // electra links the notes to the recording on Webex
                char side[2100];
                COPY(side, d->path);
                char *dot = strrchr(side, '.');
                if (dot) strcpy(dot, ".url");
                char line[1100];
                snprintf(line, sizeof(line), "%s\n", d->link);
                write_file(side, line);
            }
        } else if (d->handle == -1) {   // fixtures: fake://file/<name> is a file in the fixtures folder
            const char *last = strrchr(d->url, '/');
            char from[2100];
            snprintf(from, sizeof(from), "%s/%s", fake_dir, last ? last + 1 : d->url);
            if (last && !strncmp(last, "/slow", 5)) {   // one that never ends, to be stopped
                d->progress = 0.4;
                continue;
            }
            bool once = fake_once(from);
            st = !once && copy_file(from, d->path) ? WEB_DONE : WEB_FAILED;
            snprintf(msg, sizeof(msg), once ? "sign-in needed" : "no fixture %s", last ? last + 1 : d->url);
        } else if (d->handle == -2) {
            st = WEB_FAILED;
            snprintf(msg, sizeof(msg), d->signed_in ? "sign in to WeBeep first" : "cannot start");
        } else {
            st = web_download_poll(d->handle, &d->progress, msg, sizeof(msg));
        }
        if (st == WEB_BUSY) continue;
        if (st == WEB_FAILED && !d->signed_in && !strcmp(msg, "sign-in needed") && (fake_dir || strstr(d->url, "webeep.polimi.it"))) {
            d->signed_in = true;
            d->handle = NEEDS_SIGN_IN;
            running--;
            continue;
        }
        if (st == WEB_DONE && d->then != THEN_NOTHING) {
            d->handle = DONE_WAITING;
            running--;
            i--;   // hand it over now if the slot is free
            continue;
        } else if (st != WEB_DONE) {
            const char *base = strrchr(d->path, '/');
            char m[512];
            snprintf(m, sizeof(m), d->audio ? "Cannot read the sound of %s: %s" : "Cannot download %s: %s", base ? base + 1 : d->path, msg);
            say("%s", m);
        }
        memmove(d, d + 1, sizeof(*d) * (ndownloads - i - 1));
        ndownloads--;
        i--;
    }
}

bool courses_take_file(CourseFileReady *out) {
    if (!ready_path[0]) return false;
    COPY(out->path, ready_path);
    COPY(out->course, ready_course);
    out->then = ready_then;
    out->page = ready_page;
    out->seconds = ready_seconds;
    ready_path[0] = '\0';
    ready_page = -1;
    ready_seconds = -1;
    return true;
}

/* ================================================================ public */

void courses_init(void) {
    memset(&CO, 0, sizeof(CO));
    CO.open = -1;
    fake_dir = getenv("ELECTRA_FAKE_POLIMI");
    if (fake_dir && !fake_dir[0]) fake_dir = NULL;
    CO.supported = fake_dir || web_supported();
    static bool hops;
    if (!fake_dir && CO.supported && !hops) {   // WeBeep's login page offers a single button: Polimi login
        hops = true;
        web_add_hop("webeep.polimi.it/login/index.php", "https://webeep.polimi.it/auth/shibboleth/index.php");
        // WeBeep, the Polimi sign-in and Webex sign in with cookies that end when a browser quits
        char file[2100];
        ensure_cache_dir();
        cache_path(file, sizeof(file), "sessions");
        web_keep_sessions(file, "polimi.it,webex.com");
    }
    char path[2100];
    cache_path(path, sizeof(path), "courses.tsv");
    char *text = read_file(path);
    if (text) {
        parse_courses(text);
        CO.signed_in = true;
        free(text);
    }
    load_streams();
    load_positions();
    load_notes();
}

void courses_poll(void) {
    CO.signing_in = fake_dir ? fake_file[0] != 0 : web_signing_in();
    if (task) {
        char *res = NULL;
        WebState st = task_poll(&res);
        if (st != WEB_BUSY && st != WEB_IDLE) {
            int kind = task;
            task = T_NONE;
            got_result(kind, st, res);
        }
        free(res);
    }
    poll_downloads();
    if (opener && atomic_load(&opener->done) && !opener->dec) {
        if (!opener->info.replace) say("Cannot play the recording: %s", opener->err);
        CO.opening[0] = '\0';
        opener_abandon();
    }
}

void courses_shutdown(void) {
    if (!fake_dir && CO.supported) web_save_sessions();
    for (int i = 0; i < ndownloads; i++) {
        if (downloads[i].handle > 0) web_download_cancel(downloads[i].handle);
        audiox_free(downloads[i].job);
    }
    ndownloads = nfetches = 0;
    // streamed sound, on-demand slides and documents: nothing of it outlives the app
    char t[2048];
    courses_temp_dir(t, sizeof(t));
    nftw(t, rm_entry, 16, FTW_DEPTH | FTW_PHYS);
    task_cancel();
    opener_abandon();
}

void courses_sign_in(void) {
    CO.need_sign_in = false;
    op_start((Op){ .kind = OP_COURSES, .may_sign_in = true });
}

void courses_refresh(bool may_sign_in) {
    if (op.kind == OP_COURSES) return;
    if (!may_sign_in) {   // a quiet check: not when the list was read recently (in this run or an earlier one)
        char path[2100];
        struct stat st;
        cache_path(path, sizeof(path), "courses.tsv");
        if (stat(path, &st) == 0 && difftime(time(NULL), st.st_mtime) < COURSES_FRESH) return;
    }
    op_start((Op){ .kind = OP_COURSES, .may_sign_in = may_sign_in });
}

void courses_sign_out(void) {
    task_cancel();
    opener_abandon();
    op.kind = pending.kind = OP_NONE;
    nfetches = 0;
    if (!fake_dir) web_sign_out();
    const char *files[] = { "courses.tsv", "streams.tsv", NULL };
    char path[2100];
    for (int i = 0; files[i]; i++) {
        cache_path(path, sizeof(path), files[i]);
        remove(path);
    }
    for (int i = 0; i < CO.ncourses; i++) {
        course_file(CO.courses[i].id, path, sizeof(path));
        remove(path);
    }
    // playing positions stay: they are the user's, not the university's
    static Position keep[MAX_POSITIONS];
    int nkeep = npositions;
    memcpy(keep, positions, sizeof(keep));
    courses_init();
    memcpy(positions, keep, sizeof(keep));
    npositions = nkeep;
}

static void reload(bool may_sign_in) {
    if (CO.open >= 0) op_start((Op){ .kind = OP_COURSE, .may_sign_in = may_sign_in });
}

static void show_course(int i) {   // its lists as they were saved
    if (CO.open != i) {
        // another course's page being read would land in this one's place (tabs switch directly)
        if (op.kind == OP_COURSE) {
            task_cancel();
            op.kind = OP_NONE;
        }
        if (pending.kind == OP_COURSE) pending.kind = OP_NONE;
        CO.course_loading = CO.materials_loading = false;
        CO.open = i;
        CO.course_error[0] = '\0';
        load_course(CO.courses[i].id);
        load_choices();
    }
}

void courses_open(int i, bool may_sign_in) {
    if (i < 0 || i >= CO.ncourses) return;
    show_course(i);
    long long age = (long long)time(NULL) - CO.updated;
    if (CO.updated && age >= 0 && age < PAGE_FRESH) return;   // read moments ago: shown as saved
    reload(may_sign_in);
}

void courses_reload(void) { reload(true); }

void courses_close(void) {
    if (op.kind == OP_COURSE) {
        task_cancel();
        op.kind = OP_NONE;
    }
    if (pending.kind == OP_COURSE) pending.kind = OP_NONE;
    CO.course_loading = CO.materials_loading = false;
    CO.open = -1;
    CO.nsources = CO.nrecs = CO.nmaterials = 0;
}

void courses_play(const Recording *r) {
    if (!strcmp(CO.opening, r->key)) return;
    opener_abandon();
    Op o = { .kind = OP_PLAY, .may_sign_in = true, .source = -1 };
    COPY(o.key, r->key);
    COPY(o.title, r->title[0] ? r->title : "Recording");
    op_start(o);
}

/* ---- files that are not on this Mac */

static bool in_folder(const char *path, const char *folder) {   // one of the folders of the path
    size_t n = strlen(folder);
    for (const char *p = path; (p = strchr(p, '/')); p++)
        if (!strncmp(p + 1, folder, n) && p[1 + n] == '/') return true;
    return false;
}

// A recording saved from Webex has its name: "Matteo Matteucci's Personal Room-20261001 1421-1". It is the one of
// that day, at about that time (the lists have the lecture's own), of a course of that teacher
static bool same_webex_recording(const char *base, const char *date, const char *teachers) {
    const char *room = strstr(base, "'s Personal Room-");
    int y, m, d, hm, day, mon, year, h, min;
    if (!room || sscanf(room + 17, "%4d%2d%2d %4d", &y, &m, &d, &hm) != 4) return false;
    if (sscanf(date, "%d/%d/%d %d:%d", &day, &mon, &year, &h, &min) != 5 || d != day || m != mon || y != year) return false;
    if (abs(hm / 100 * 60 + hm % 100 - (h * 60 + min)) > 45) return false;
    char surname[64];
    const char *from = room;
    while (from > base && from[-1] != ' ') from--;
    snprintf(surname, sizeof(surname), "%.*s", (int)(room - from), from);
    return strlen(surname) > 2 && strcasestr(teachers, surname);
}

bool courses_find_remote(const char *file, const char *near, RemoteFile *out) {
    memset(out, 0, sizeof(*out));
    char page[LINK_LEN], base[400];
    if (courses_stream_for_file(file, page, sizeof(page))) {   // deleted from the app, which wrote down where it is
        out->kind = REMOTE_STREAM;
        COPY(out->url, page);
        return true;
    }
    const char *name = strrchr(file, '/');
    name = name ? name + 1 : file;
    base_of(file, base, sizeof(base));
    // 5 its very path; its name 4 in that course's folder, 3 in the course that is near, 2 in any; 1 the day and the time
    int best = 0, others = 0;
    for (int c = 0; c < CO.ncourses; c++) {
        char path[2100], dir[2048], folder[256];
        course_file(CO.courses[c].id, path, sizeof(path));
        char *text = read_file(path), *save = NULL;
        if (!text) continue;
        course_dir_of(CO.courses[c].name, dir, sizeof(dir));
        safe_name(CO.courses[c].name, folder, sizeof(folder));
        int here = in_folder(file, folder) ? 4 : near[0] && !strcmp(near, CO.courses[c].name) ? 3 : 2;
        for (char *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            char *f[10], full[2400];
            int n = split(line, f, 10), score = 0;
            RemoteFile r = { .course = c };
            if (!strcmp(f[0], "M") && n >= 6 && f[4][0]) {
                CourseFile m = { 0 };
                COPY(m.folder, f[2]);
                COPY(m.name, f[3]);
                COPY(m.file, f[4]);
                material_path_in(dir, &m, full, sizeof(full));
                const char *own = strrchr(full, '/') + 1;
                score = !strcmp(full, file) ? 5 : !strcmp(own, name) ? here : 0;
                r.kind = REMOTE_FILE;
                link_of(f[5], r.url, sizeof(r.url));
            } else if (!strcmp(f[0], "R") && n >= 9) {
                Recording rec = { 0 };
                COPY(rec.key, f[2]);
                COPY(rec.date, f[3]);
                COPY(rec.title, f[5]);
                recording_path_in(dir, &rec, full, sizeof(full));
                char own[400], title[400];
                base_of(full, own, sizeof(own));
                safe_name(rec.title, title, sizeof(title));
                // by hand from RecMan it has its title only, or its beginning, without what the teacher added
                size_t len = strlen(base);
                score = !strcmp(full, file) ? 5 : !strcmp(own, base) || !strcmp(title, base) || (len >= 20 && !strncmp(title, base, len)) ? here
                      : same_webex_recording(base, rec.date, CO.courses[c].detail) ? 1 : 0;
                const StreamEntry *e = find_stream(rec.key, NULL);
                r.kind = e ? REMOTE_STREAM : REMOTE_RECORDING;
                COPY(r.url, e ? e->path : "");
                COPY(r.key, rec.key);
            }
            if (!score) continue;
            if (score > best) {
                best = score;
                others = 0;
                *out = r;
            } else if (score == best && (strcmp(out->url, r.url) != 0 || strcmp(out->key, r.key) != 0)) {
                others++;
            }
        }
        free(text);
    }
    if (best <= 2 && others) best = 0;   // files of that name in several courses: not for us to choose
    if (!best) memset(out, 0, sizeof(*out));   // REMOTE_NONE
    return best > 0;
}

void courses_play_at(const RemoteFile *r, double seconds) {
    if (!strcmp(CO.opening, r->key)) return;
    show_course(r->course);
    const Recording *rec = find_rec(r->key);
    opener_abandon();
    Op o = { .kind = OP_PLAY, .may_sign_in = true, .source = -1, .exact = true, .seconds = seconds };
    COPY(o.key, r->key);
    COPY(o.title, rec && rec->title[0] ? rec->title : "Recording");
    op_start(o);
}

void courses_cancel_play(void) {
    if ((op.kind == OP_PLAY && !op.fetch) || (op.kind == OP_STREAM && !op.replace)) {
        task_cancel();
        op_end();
    }
    opener_abandon();
    CO.opening[0] = '\0';
}

bool courses_is_stream(const char *path) {
    return strstr(path, ".webex.com/recordingservice/") || (fake_dir && !strncmp(path, "fake://", 7));
}

static void stream_op(const char *path, double seconds, bool replace, bool may_sign_in) {
    Op o = { .kind = OP_STREAM, .may_sign_in = may_sign_in, .seconds = seconds, .replace = replace, .never_ask = replace && !may_sign_in };
    COPY(o.path, path);
    if (op.kind == OP_STREAM && !strcmp(op.path, path)) return;
    if (!replace) {   // opening it for a tab: whatever else was opening stops
        if (!strcmp(CO.opening, path)) return;
        opener_abandon();
        StreamEntry *e = find_stream(NULL, path);
        COPY(o.title, e && e->title[0] ? e->title : "Recording");
    }
    op_start(o);
}

void courses_reopen(const char *path, double seconds) { stream_op(path, seconds, false, true); }
void courses_resume(const char *path, double seconds) { stream_op(path, seconds, false, false); }

bool courses_reconnect(const char *path, bool may_sign_in) {
    // not over a sign-in under way (its window would close), nor another recording being opened
    if (CO.signing_in || opener || op.kind == OP_PLAY || op.kind == OP_STREAM) return false;
    CO.need_sign_in = false;   // this will tell
    stream_op(path, 0, true, may_sign_in);
    return true;
}

void courses_cancel_reconnect(const char *path) {
    if (op.kind == OP_STREAM && op.replace && !strcmp(op.path, path)) {
        task_cancel();
        op_end();
    }
    if (opener && opener->info.replace && !strcmp(opener->info.path, path)) opener_abandon();
}

bool courses_reconnecting(const char *path) {
    return (op.kind == OP_STREAM && op.replace && !strcmp(op.path, path)) ||
           (opener && opener->info.replace && !strcmp(opener->info.path, path));
}

bool courses_take_stream(StreamReady *out) {
    if (!opener || !atomic_load(&opener->done) || !opener->dec) return false;
    *out = opener->info;
    out->dec = opener->dec;
    opener->dec = NULL;
    opener_release(opener);
    opener = NULL;
    if (!out->replace && !strcmp(CO.opening, out->key)) CO.opening[0] = '\0';
    return true;
}

bool courses_take_message(char *out, int outlen) {
    if (!message[0]) return false;
    snprintf(out, outlen, "%s", message);
    message[0] = '\0';
    return true;
}
