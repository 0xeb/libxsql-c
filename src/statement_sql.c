// Copyright (c) 2024-2026 Elias Bachaalany
// SPDX-License-Identifier: LicenseRef-Human-Origin-Source-1.0
//
// This file is licensed under the Human-Origin Source License v1.0.
// See LICENSE.

// statement_sql.c — safe single-statement SQL preflight and O(N) statement split.

#include "internal/statement_sql.h"

#include <libxsqlc/script.h>
#include <libxsqlc/status.h>

#include "internal/internal.h"
#include "internal/strbuf.h"

#include <sqlite3.h>

#include <ctype.h>
#include <stdio.h>
#include <string.h>

static void set_err(char *buf, size_t size, const char *msg) {
    if (buf && size > 0) {
        snprintf(buf, size, "%s", msg ? msg : "");
    }
}

static bool is_sql_space(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f';
}

static bool is_id_char(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '$' || c >= 0x80;
}

static size_t scan_quoted(const char *sql, size_t len, size_t pos) {
    char open = sql[pos];
    char close = (open == '[') ? ']' : open;
    ++pos;
    while (pos < len) {
        char cur = sql[pos++];
        if (cur != close) {
            continue;
        }
        if (close != ']' && pos < len && sql[pos] == close) {
            ++pos;
        } else {
            break;
        }
    }
    return pos;
}

static bool scan_comment(const char *sql, size_t len, size_t pos,
                         size_t *after_out) {
    if (pos + 1 < len && sql[pos] == '-' && sql[pos + 1] == '-') {
        pos += 2;
        while (pos < len && sql[pos] != '\n') {
            ++pos;
        }
        if (pos < len) {
            ++pos;
        }
        *after_out = pos;
        return true;
    }
    if (pos + 1 < len && sql[pos] == '/' && sql[pos + 1] == '*') {
        pos += 2;
        while (pos + 1 < len && !(sql[pos] == '*' && sql[pos + 1] == '/')) {
            ++pos;
        }
        *after_out = (pos + 1 < len) ? (pos + 2) : len;
        return true;
    }
    return false;
}

static bool scan_param_token(const char *sql, size_t len, size_t pos,
                             size_t *after_out) {
    ++pos;
    size_t names = 0;
    while (pos < len) {
        unsigned char c = (unsigned char)sql[pos];
        if (is_id_char(c)) {
            ++names;
            ++pos;
        } else if (pos + 1 < len && sql[pos] == ':' && sql[pos + 1] == ':') {
            pos += 2;
        } else if (c == '(' && names > 0) {
            ++pos;
            while (pos < len && !is_sql_space((unsigned char)sql[pos]) &&
                   sql[pos] != ')') {
                ++pos;
            }
            if (pos == len || sql[pos] != ')') {
                return false;
            }
            ++pos;
            break;
        } else {
            break;
        }
    }
    if (names == 0) {
        return false;
    }
    *after_out = pos;
    return true;
}

size_t xsqlc_skip_prepared_sql_trivia(const char *sql, size_t len, size_t pos) {
    while (pos < len) {
        unsigned char c = (unsigned char)sql[pos];
        if (is_sql_space(c) || c == ';') {
            ++pos;
            continue;
        }
        if (pos + 2 < len && c == 0xEF &&
            (unsigned char)sql[pos + 1] == 0xBB &&
            (unsigned char)sql[pos + 2] == 0xBF) {
            pos += 3;
            continue;
        }
        size_t after = 0;
        if (scan_comment(sql, len, pos, &after)) {
            pos = after;
            continue;
        }
        break;
    }
    return pos;
}

static bool next_word_eq(const char *sql, size_t len, size_t *pos,
                         const char *expected) {
    *pos = xsqlc_skip_prepared_sql_trivia(sql, len, *pos);
    size_t start = *pos;
    while (*pos < len && is_id_char((unsigned char)sql[*pos])) {
        ++(*pos);
    }
    size_t wlen = *pos - start;
    size_t elen = strlen(expected);
    if (wlen != elen) {
        return false;
    }
    for (size_t i = 0; i < wlen; ++i) {
        if (tolower((unsigned char)sql[start + i]) !=
            tolower((unsigned char)expected[i])) {
            return false;
        }
    }
    return true;
}

static void peek_word(const char *sql, size_t len, size_t *pos,
                      size_t *wstart, size_t *wlen) {
    *pos = xsqlc_skip_prepared_sql_trivia(sql, len, *pos);
    *wstart = *pos;
    while (*pos < len && is_id_char((unsigned char)sql[*pos])) {
        ++(*pos);
    }
    *wlen = *pos - *wstart;
}

static bool slice_ieq(const char *s, size_t n, const char *lit) {
    size_t m = strlen(lit);
    if (n != m) {
        return false;
    }
    for (size_t i = 0; i < n; ++i) {
        if (tolower((unsigned char)s[i]) != tolower((unsigned char)lit[i])) {
            return false;
        }
    }
    return true;
}

bool xsqlc_prepared_sql_is_pragma(const char *sql, size_t len) {
    if (!sql) {
        return false;
    }
    size_t pos = 0;
    size_t ws = 0, wl = 0;
    peek_word(sql, len, &pos, &ws, &wl);
    if (slice_ieq(sql + ws, wl, "explain")) {
        peek_word(sql, len, &pos, &ws, &wl);
        if (slice_ieq(sql + ws, wl, "query")) {
            if (!next_word_eq(sql, len, &pos, "plan")) {
                return false;
            }
            peek_word(sql, len, &pos, &ws, &wl);
        }
    }
    return slice_ieq(sql + ws, wl, "pragma");
}

int xsqlc_collect_safe_prepared_statement(const char *sql, size_t len,
                                          char **out_stmt,
                                          int (*interrupted)(void *),
                                          void *user,
                                          char *err_buf, size_t err_size) {
    if (!out_stmt) {
        return XSQL_MISUSE;
    }
    *out_stmt = NULL;
    if (!sql) {
        set_err(err_buf, err_size, "Prepared SQL requires exactly one statement");
        return XSQL_ERROR;
    }
    if (memchr(sql, '\0', len) != NULL) {
        set_err(err_buf, err_size, "Prepared SQL cannot contain NUL bytes");
        return XSQL_ERROR;
    }
    if (xsqlc_prepared_sql_is_pragma(sql, len)) {
        set_err(err_buf, err_size, "Prepared SQL does not support PRAGMA statements");
        return XSQL_ERROR;
    }
    size_t start = xsqlc_skip_prepared_sql_trivia(sql, len, 0);
    if (start == len) {
        set_err(err_buf, err_size, "Prepared SQL requires exactly one statement");
        return XSQL_ERROR;
    }

    xsqlc_strbuf completion;
    xsqlc_sb_init(&completion);
    size_t i = start;
    while (i < len) {
        if (interrupted && interrupted(user)) {
            xsqlc_sb_free(&completion);
            set_err(err_buf, err_size, "Statement preflight interrupted");
            return XSQL_INTERRUPT;
        }
        size_t begin = i;
        char ch = sql[i];
        if (ch == '$' || ch == ':' || ch == '@' || ch == '#') {
            size_t after = 0;
            if (!scan_param_token(sql, len, i, &after)) {
                xsqlc_sb_free(&completion);
                set_err(err_buf, err_size, "Invalid prepared SQL parameter token");
                return XSQL_ERROR;
            }
            i = after;
            xsqlc_sb_putc(&completion, '?');
        } else if (is_id_char((unsigned char)ch)) {
            ++i;
            while (i < len && is_id_char((unsigned char)sql[i])) {
                ++i;
            }
            xsqlc_sb_append_len(&completion, sql + begin, i - begin);
        } else if (ch == '\'' || ch == '"' || ch == '`' || ch == '[') {
            i = scan_quoted(sql, len, i);
            xsqlc_sb_append_len(&completion, sql + begin, i - begin);
        } else {
            size_t after = 0;
            if (scan_comment(sql, len, i, &after)) {
                i = after;
                xsqlc_sb_append_len(&completion, sql + begin, i - begin);
            } else {
                ++i;
                xsqlc_sb_putc(&completion, ch);
                if (xsqlc_sb_oom(&completion)) {
                    xsqlc_sb_free(&completion);
                    set_err(err_buf, err_size, "out of memory");
                    return XSQL_NO_MEMORY;
                }
                if (ch == ';' && sqlite3_complete(xsqlc_sb_cstr(&completion))) {
                    if (xsqlc_skip_prepared_sql_trivia(sql, len, i) != len) {
                        xsqlc_sb_free(&completion);
                        set_err(err_buf, err_size,
                                "Prepared SQL requires exactly one statement");
                        return XSQL_ERROR;
                    }
                    xsqlc_sb_free(&completion);
                    size_t slen = i - start;
                    char *copy = (char *)xsqlc_malloc(slen + 1);
                    if (!copy) {
                        set_err(err_buf, err_size, "out of memory");
                        return XSQL_NO_MEMORY;
                    }
                    memcpy(copy, sql + start, slen);
                    copy[slen] = '\0';
                    *out_stmt = copy;
                    return XSQL_OK;
                }
            }
        }
        if (xsqlc_sb_oom(&completion)) {
            xsqlc_sb_free(&completion);
            set_err(err_buf, err_size, "out of memory");
            return XSQL_NO_MEMORY;
        }
    }
    xsqlc_sb_free(&completion);
    size_t slen = len - start;
    char *copy = (char *)xsqlc_malloc(slen + 1);
    if (!copy) {
        set_err(err_buf, err_size, "out of memory");
        return XSQL_NO_MEMORY;
    }
    memcpy(copy, sql + start, slen);
    copy[slen] = '\0';
    *out_stmt = copy;
    return XSQL_OK;
}

static bool split_push_trimmed(char ***arr, size_t *n, size_t *cap,
                               const char *data, size_t len) {
    size_t start = 0;
    while (start < len && isspace((unsigned char)data[start])) {
        ++start;
    }
    size_t end = len;
    while (end > start && isspace((unsigned char)data[end - 1])) {
        --end;
    }
    if (end == start) {
        return true;
    }
    if (*n == *cap) {
        size_t new_cap = *cap ? *cap * 2 : 8;
        size_t bytes = 0;
        if (!xsqlc_mul_ok(new_cap, sizeof(char *), &bytes)) {
            return false;
        }
        char **grown = (char **)xsqlc_realloc(*arr, bytes);
        if (!grown) {
            return false;
        }
        *arr = grown;
        *cap = new_cap;
    }
    size_t sub = end - start;
    char *copy = (char *)xsqlc_malloc(sub + 1);
    if (!copy) {
        return false;
    }
    memcpy(copy, data + start, sub);
    copy[sub] = '\0';
    (*arr)[(*n)++] = copy;
    return true;
}

int xsqlc_split_sql_statements(const char *script, char ***out, size_t *count) {
    if (!out || !count) {
        return XSQL_MISUSE;
    }
    *out = NULL;
    *count = 0;
    if (!script) {
        return XSQL_OK;
    }

    char **stmts = NULL;
    size_t n = 0, cap = 0;
    xsqlc_strbuf cur;
    xsqlc_sb_init(&cur);
    int rc = XSQL_OK;

    size_t len = strlen(script);
    size_t i = 0;
    while (i < len) {
        size_t begin = i;
        char ch = script[i];
        if (ch == '\'' || ch == '"' || ch == '`' || ch == '[') {
            i = scan_quoted(script, len, i);
            xsqlc_sb_append_len(&cur, script + begin, i - begin);
        } else {
            size_t after = 0;
            if (scan_comment(script, len, i, &after)) {
                i = after;
                xsqlc_sb_append_len(&cur, script + begin, i - begin);
            } else {
                ++i;
                xsqlc_sb_putc(&cur, ch);
                if (xsqlc_sb_oom(&cur)) {
                    rc = XSQL_NO_MEMORY;
                    goto done;
                }
                if (ch == ';' && sqlite3_complete(xsqlc_sb_cstr(&cur))) {
                    if (!split_push_trimmed(&stmts, &n, &cap, cur.data, cur.len)) {
                        rc = XSQL_NO_MEMORY;
                        goto done;
                    }
                    xsqlc_sb_free(&cur);
                    xsqlc_sb_init(&cur);
                }
            }
        }
        if (xsqlc_sb_oom(&cur)) {
            rc = XSQL_NO_MEMORY;
            goto done;
        }
    }
    if (cur.data && !split_push_trimmed(&stmts, &n, &cap, cur.data, cur.len)) {
        rc = XSQL_NO_MEMORY;
        goto done;
    }

done:
    xsqlc_sb_free(&cur);
    if (rc != XSQL_OK) {
        xsql_free_strings(stmts, n);
        return rc;
    }
    *out = stmts;
    *count = n;
    return XSQL_OK;
}
