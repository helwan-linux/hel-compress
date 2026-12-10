#ifndef HELC_UTILS_H
#define HELC_UTILS_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

void  fmt_size(uint64_t n, char *buf, size_t cap);          /* "1.5 MiB" */
void  fmt_mode(int kind, uint32_t mode, char out[11]);       /* "drwxr-xr-x" */
void  fmt_time(int64_t t, char *buf, size_t cap);            /* "2026-12-10 14:03" */
void  print_name(FILE *f, const char *s);                    /* escapes control characters */
int   parse_size(const char *s, uint64_t *out);              /* 4096, 64K, 4M, 1G */
int   term_width(void);
/* Reads a password without echo from the terminal. Returns 0 on success. */
int   prompt_password(const char *prompt, char *buf, size_t cap);
int   read_password_file(const char *path, char *buf, size_t cap);
int   read_password_stdin(char *buf, size_t cap);

#endif
