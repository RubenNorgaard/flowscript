/*
 * fs_text - the text protocol helpers shared by fsd (the runner daemon) and fsdev (the device
 * runtime): words, quoted strings, values written by type, hex.  The syntax is the scenario
 * syntax of flowscript/runner.py and fsrun.c.
 */
#ifndef FS_TEXT_H
#define FS_TEXT_H

#include "flowscript.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Whitespace separated words; a word starting with '"' runs to the closing quote (backslash
 * escapes), one starting with '{' or '[' (json) to the matching bracket outside strings.  Writes NULs into line.  Returns the number of words, or -1 if more than max. */
int fst_split_words(char *line, char **w, int max);

/* "..." with \" \\ \n \t \xNN escapes -> bytes in out (NUL terminated).  Length, or -1. */
int fst_unquote(const char *text, char *out, int size);

/* The text of a value of type t (int, float, "str" or bare str, time as ISO or ms, json
 * text).  A str or json text is copied to buf.  0, or -1 if the text is not a value of that type. */
int fst_parse_value(int t, const char *text, char *buf, int size, fs_value *out);

/* Hex digit value, or -1. */
int fst_hexval(int c);

/* Hex text -> bytes in out (at most cap).  Number of bytes, or -1 if invalid or too long. */
long fst_unhex(const char *s, uint8_t *out, size_t cap);

/* Bytes as "..." with escapes (values.quote) into out; returns the full length (writes at most
 * size-1 + NUL). */
int fst_quote(const char *s, size_t n, char *out, int size);

#ifdef __cplusplus
}
#endif
#endif
