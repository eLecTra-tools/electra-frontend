// script.h - Helpers for the command language: tokenizer and a JSON string builder
#ifndef ELECTRA_SCRIPT_H
#define ELECTRA_SCRIPT_H

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    char *buf;
    size_t len, cap;
} SB;

void sb_init(SB *sb);
void sb_free(SB *sb);
void sb_clear(SB *sb);
void sb_puts(SB *sb, const char *s);
void sb_printf(SB *sb, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void sb_json_str(SB *sb, const char *s);   // appends a quoted, escaped JSON string
void sb_json_num(SB *sb, double v);         // integers without decimals, NaN/inf as null

// Splits a command line into words. Supports "double" (with \ escapes) and
// 'single' quotes; a word starting with # ends the line. Words are stored in
// `store`. Returns the word count, or -1 on an unterminated quote.
int script_split(const char *line, char **argv, int max_args, char *store, size_t store_len);

// Compares a state value with an expectation: == != < <= > >= ~ (substring).
// Numbers are compared numerically when both sides parse as numbers.
bool script_compare(const char *actual, const char *op, const char *expected, bool *valid_op);

#endif
