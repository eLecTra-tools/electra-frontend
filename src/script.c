// script.c - Helpers for the command language: tokenizer and a JSON string builder
#include "script.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void sb_init(SB *sb) { memset(sb, 0, sizeof(*sb)); }
void sb_free(SB *sb) { free(sb->buf); sb_init(sb); }

void sb_clear(SB *sb) {
    sb->len = 0;
    if (sb->buf) sb->buf[0] = '\0';
}

static void sb_reserve(SB *sb, size_t extra) {
    if (sb->len + extra + 1 <= sb->cap) return;
    size_t cap = sb->cap ? sb->cap : 256;
    while (cap < sb->len + extra + 1) cap *= 2;
    char *b = realloc(sb->buf, cap);
    if (!b) abort();
    sb->buf = b;
    sb->cap = cap;
}

void sb_puts(SB *sb, const char *s) {
    size_t n = strlen(s);
    sb_reserve(sb, n);
    memcpy(sb->buf + sb->len, s, n + 1);
    sb->len += n;
}

void sb_printf(SB *sb, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    sb_reserve(sb, (size_t)n);
    va_start(ap, fmt);
    vsnprintf(sb->buf + sb->len, (size_t)n + 1, fmt, ap);
    va_end(ap);
    sb->len += (size_t)n;
}

void sb_json_str(SB *sb, const char *s) {
    sb_puts(sb, "\"");
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        switch (*p) {
        case '"': sb_puts(sb, "\\\""); break;
        case '\\': sb_puts(sb, "\\\\"); break;
        case '\n': sb_puts(sb, "\\n"); break;
        case '\r': sb_puts(sb, "\\r"); break;
        case '\t': sb_puts(sb, "\\t"); break;
        default:
            if (*p < 0x20) sb_printf(sb, "\\u%04x", *p);
            else {
                char c[2] = { (char)*p, 0 };
                sb_puts(sb, c);
            }
        }
    }
    sb_puts(sb, "\"");
}

void sb_json_num(SB *sb, double v) {
    if (isnan(v) || isinf(v)) sb_puts(sb, "null");
    else if (v == floor(v) && fabs(v) < 1e15) sb_printf(sb, "%.0f", v);
    else sb_printf(sb, "%.4f", v);
}

int script_split(const char *line, char **argv, int max_args, char *store, size_t store_len) {
    int argc = 0;
    size_t k = 0;
    const char *p = line;
    for (;;) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (!*p || *p == '#') break;
        if (argc == max_args || k >= store_len) return argc;
        argv[argc++] = store + k;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
            if (*p == '"' || *p == '\'') {
                char q = *p++;
                while (*p && *p != q) {
                    if (q == '"' && *p == '\\' && p[1]) {
                        p++;
                        char c = *p == 'n' ? '\n' : *p == 't' ? '\t' : *p;
                        if (k < store_len - 1) store[k++] = c;
                        p++;
                        continue;
                    }
                    if (k < store_len - 1) store[k++] = *p;
                    p++;
                }
                if (*p != q) return -1;
                p++;
            } else {
                if (k < store_len - 1) store[k++] = *p;
                p++;
            }
        }
        store[k < store_len ? k++ : store_len - 1] = '\0';
    }
    return argc;
}

static bool parse_num(const char *s, double *v) {
    char *end;
    *v = strtod(s, &end);
    return end != s && *end == '\0';
}

bool script_compare(const char *actual, const char *op, const char *expected, bool *valid_op) {
    double a, b;
    bool nums = parse_num(actual, &a) && parse_num(expected, &b);
    int cmp = nums ? (a < b ? -1 : a > b ? 1 : 0) : strcmp(actual, expected);
    *valid_op = true;
    if (!strcmp(op, "==")) return cmp == 0;
    if (!strcmp(op, "!=")) return cmp != 0;
    if (!strcmp(op, "<")) return cmp < 0;
    if (!strcmp(op, "<=")) return cmp <= 0;
    if (!strcmp(op, ">")) return cmp > 0;
    if (!strcmp(op, ">=")) return cmp >= 0;
    if (!strcmp(op, "~")) return strstr(actual, expected) != NULL;
    if (!strcmp(op, "!~")) return strstr(actual, expected) == NULL;
    *valid_op = false;
    return false;
}
