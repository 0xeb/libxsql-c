// Copyright (c) 2024-2026 Elias Bachaalany
// SPDX-License-Identifier: LicenseRef-Human-Origin-Source-1.0
//
// This file is licensed under the Human-Origin Source License v1.0.
// See LICENSE.

// bound_query.c — xsql.bound-query.v1 parameter JSON codec & request builder.

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif

#include <libxsqlc/bound_query.h>

#include "internal/internal.h"
#include "internal/json.h"
#include "internal/strbuf.h"

#include <sqlite3.h>

#include <errno.h>
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__APPLE__)
#  include <xlocale.h>
#endif

static void set_out_err(char **out_error, const char *msg) {
    if (out_error) {
        *out_error = xsqlc_strdup(msg ? msg : "error");
    }
}

static bool is_valid_utf8(const unsigned char *s, size_t len) {
    size_t i = 0;
    while (i < len) {
        unsigned char b0 = s[i];
        if (b0 <= 0x7F) {
            ++i;
            continue;
        }
        if (b0 >= 0xC2 && b0 <= 0xDF) {
            if (i + 1 >= len || (s[i + 1] & 0xC0) != 0x80) {
                return false;
            }
            i += 2;
            continue;
        }
        if (b0 >= 0xE0 && b0 <= 0xEF) {
            if (i + 2 >= len) {
                return false;
            }
            unsigned char b1 = s[i + 1], b2 = s[i + 2];
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80) {
                return false;
            }
            if (b0 == 0xE0 && b1 < 0xA0) return false;
            if (b0 == 0xED && b1 >= 0xA0) return false;
            i += 3;
            continue;
        }
        if (b0 >= 0xF0 && b0 <= 0xF4) {
            if (i + 3 >= len) {
                return false;
            }
            unsigned char b1 = s[i + 1], b2 = s[i + 2], b3 = s[i + 3];
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80 ||
                (b3 & 0xC0) != 0x80) {
                return false;
            }
            if (b0 == 0xF0 && b1 < 0x90) return false;
            if (b0 == 0xF4 && b1 >= 0x90) return false;
            i += 4;
            continue;
        }
        return false;
    }
    return true;
}

static void append_base64(xsqlc_strbuf *sb, const unsigned char *data,
                          size_t len) {
    static const char tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t i = 0;
    while (i + 3 <= len) {
        unsigned int v = ((unsigned int)data[i] << 16) |
                         ((unsigned int)data[i + 1] << 8) |
                         (unsigned int)data[i + 2];
        char out[4] = {
            tbl[(v >> 18) & 63],
            tbl[(v >> 12) & 63],
            tbl[(v >> 6) & 63],
            tbl[v & 63],
        };
        xsqlc_sb_append_len(sb, out, 4);
        i += 3;
    }
    if (i < len) {
        unsigned int v = (unsigned int)data[i] << 16;
        if (i + 1 < len) {
            v |= (unsigned int)data[i + 1] << 8;
        }
        char out[4] = {
            tbl[(v >> 18) & 63],
            tbl[(v >> 12) & 63],
            (i + 1 < len) ? tbl[(v >> 6) & 63] : '=',
            '=',
        };
        xsqlc_sb_append_len(sb, out, 4);
    }
}

static int b64_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return (int)(c - 'A');
    if (c >= 'a' && c <= 'z') return (int)(c - 'a' + 26);
    if (c >= '0' && c <= '9') return (int)(c - '0' + 52);
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static int decode_canonical_base64(const char *s, size_t len,
                                   unsigned char **out_bytes, size_t *out_len) {
    *out_bytes = NULL;
    *out_len = 0;
    if (len == 0) {
        return XSQL_OK;
    }
    if ((len & 3u) != 0) {
        return XSQL_ERROR;
    }
    size_t pad = 0;
    if (s[len - 1] == '=') {
        ++pad;
        if (s[len - 2] == '=') {
            ++pad;
        }
    }
    size_t decoded_len = (len / 4) * 3 - pad;
    unsigned char *buf = (unsigned char *)xsqlc_malloc(decoded_len ? decoded_len : 1);
    if (!buf) {
        return XSQL_NO_MEMORY;
    }
    size_t pos = 0;
    for (size_t i = 0; i < len; i += 4) {
        int a = b64_val((unsigned char)s[i]);
        int b = b64_val((unsigned char)s[i + 1]);
        bool last_group = (i + 4 == len);
        int c = (last_group && pad >= 2 && s[i + 2] == '=')
                    ? 0
                    : b64_val((unsigned char)s[i + 2]);
        int d = (last_group && pad >= 1 && s[i + 3] == '=')
                    ? 0
                    : b64_val((unsigned char)s[i + 3]);
        if (a < 0 || b < 0 || c < 0 || d < 0) {
            xsqlc_free(buf);
            return XSQL_ERROR;
        }
        if (last_group && pad == 2 && (b & 0x0F) != 0) {
            xsqlc_free(buf);
            return XSQL_ERROR;
        }
        if (last_group && pad == 1 && (c & 0x03) != 0) {
            xsqlc_free(buf);
            return XSQL_ERROR;
        }
        unsigned int triple = ((unsigned int)a << 18) | ((unsigned int)b << 12) |
                              ((unsigned int)c << 6) | (unsigned int)d;
        buf[pos++] = (unsigned char)((triple >> 16) & 0xFF);
        if (!last_group || pad < 2) {
            buf[pos++] = (unsigned char)((triple >> 8) & 0xFF);
        }
        if (!last_group || pad == 0) {
            buf[pos++] = (unsigned char)(triple & 0xFF);
        }
    }
    *out_bytes = buf;
    *out_len = decoded_len;
    return XSQL_OK;
}

static bool parse_strict_int64(const char *s, size_t len, int64_t *out) {
    if (len == 0) {
        return false;
    }
    size_t i = 0;
    bool neg = false;
    if (s[0] == '-') {
        neg = true;
        i = 1;
        if (len == 1) {
            return false;
        }
    }
    if (s[i] == '0' && i + 1 < len) {
        return false;
    }
    if (neg && len == 2 && s[1] == '0') {
        return false;
    }
    uint64_t limit = neg ? ((uint64_t)INT64_MAX + 1u) : (uint64_t)INT64_MAX;
    uint64_t acc = 0;
    for (; i < len; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (c < '0' || c > '9') {
            return false;
        }
        uint64_t digit = (uint64_t)(c - '0');
        if (acc > (limit - digit) / 10u) {
            return false;
        }
        acc = acc * 10u + digit;
    }
    if (neg) {
        *out = (acc == (uint64_t)INT64_MAX + 1u) ? INT64_MIN : -(int64_t)acc;
    } else {
        *out = (int64_t)acc;
    }
    return true;
}

static double parse_double_c_locale(const char *s, char **end) {
#if defined(_MSC_VER)
    _locale_t loc = _create_locale(LC_NUMERIC, "C");
    if (loc) {
        errno = 0;
        double v = _strtod_l(s, end, loc);
        _free_locale(loc);
        return v;
    }
    errno = 0;
    return strtod(s, end);
#elif !defined(_WIN32)
    locale_t loc = newlocale(LC_NUMERIC_MASK, "C", (locale_t)0);
    if (loc != (locale_t)0) {
        locale_t prev = uselocale(loc);
        errno = 0;
        double v = strtod(s, end);
        uselocale(prev);
        freelocale(loc);
        return v;
    }
    errno = 0;
    return strtod(s, end);
#else
    errno = 0;
    return strtod(s, end);
#endif
}

static bool parse_strict_float64(const char *s, size_t len, double *out) {
    if (len == 0 || memchr(s, '\0', len) != NULL) {
        return false;
    }
    size_t i = 0;
    if (s[i] == '-') {
        ++i;
    }
    bool nonzero_sig = false;
    size_t int_digits = 0;
    while (i < len && s[i] >= '0' && s[i] <= '9') {
        if (s[i] != '0') {
            nonzero_sig = true;
        }
        ++int_digits;
        ++i;
    }
    size_t frac_digits = 0;
    if (i < len && s[i] == '.') {
        ++i;
        while (i < len && s[i] >= '0' && s[i] <= '9') {
            if (s[i] != '0') {
                nonzero_sig = true;
            }
            ++frac_digits;
            ++i;
        }
    }
    if (int_digits == 0 && frac_digits == 0) {
        return false;
    }
    if (i < len && (s[i] == 'e' || s[i] == 'E')) {
        ++i;
        if (i < len && (s[i] == '+' || s[i] == '-')) {
            ++i;
        }
        size_t exp_digits = 0;
        while (i < len && s[i] >= '0' && s[i] <= '9') {
            ++exp_digits;
            ++i;
        }
        if (exp_digits == 0) {
            return false;
        }
    }
    if (i != len) {
        return false;
    }
    char buf[128];
    char *copy = buf;
    if (len >= sizeof(buf)) {
        copy = (char *)xsqlc_malloc(len + 1);
        if (!copy) {
            return false;
        }
    }
    memcpy(copy, s, len);
    copy[len] = '\0';
    char *end = NULL;
    double v = parse_double_c_locale(copy, &end);
    bool ok = (end == copy + len) && isfinite(v) &&
              !(nonzero_sig && v == 0.0);
    if (copy != buf) {
        xsqlc_free(copy);
    }
    if (!ok) {
        return false;
    }
    *out = v;
    return true;
}

static int append_encoded_params(xsqlc_strbuf *sb, const xsql_param *params,
                                 size_t count, char **out_error) {
    xsqlc_sb_putc(sb, '[');
    for (size_t i = 0; i < count; ++i) {
        if (i > 0) {
            xsqlc_sb_putc(sb, ',');
        }
        const xsql_param *p = &params[i];
        switch (p->type) {
            case XSQL_PARAM_NULL:
                xsqlc_sb_append(sb, "{\"type\":\"null\"}");
                break;
            case XSQL_PARAM_INT64: {
                char num[32];
                sqlite3_snprintf((int)sizeof(num), num, "%lld",
                                 (long long)p->i64);
                xsqlc_sb_append(sb, "{\"type\":\"int64\",\"value\":");
                xsqlc_json_append_string(sb, num, strlen(num));
                xsqlc_sb_putc(sb, '}');
                break;
            }
            case XSQL_PARAM_DOUBLE: {
                if (!isfinite(p->f64)) {
                    set_out_err(out_error,
                                "bound float64 parameter must be finite");
                    return XSQL_ERROR;
                }
                char num[64];
                if (p->f64 == 0.0) {
                    snprintf(num, sizeof(num), "%s",
                             signbit(p->f64) ? "-0" : "0");
                } else {
                    sqlite3_snprintf((int)sizeof(num), num, "%!.17g", p->f64);
                }
                xsqlc_sb_append(sb, "{\"type\":\"float64\",\"value\":");
                xsqlc_json_append_string(sb, num, strlen(num));
                xsqlc_sb_putc(sb, '}');
                break;
            }
            case XSQL_PARAM_TEXT: {
                const unsigned char *bytes =
                    p->data ? (const unsigned char *)p->data : (const unsigned char *)"";
                if (p->len > 0 && !p->data) {
                    set_out_err(out_error, "bound text parameter has NULL data");
                    return XSQL_MISUSE;
                }
                if (!is_valid_utf8(bytes, p->len)) {
                    set_out_err(out_error,
                                "bound text parameter must be valid UTF-8");
                    return XSQL_ERROR;
                }
                xsqlc_sb_append(sb, "{\"type\":\"text\",\"value\":");
                xsqlc_json_append_string(sb, (const char *)bytes, p->len);
                xsqlc_sb_putc(sb, '}');
                break;
            }
            case XSQL_PARAM_BLOB: {
                if (p->len > 0 && !p->data) {
                    set_out_err(out_error, "bound blob parameter has NULL data");
                    return XSQL_MISUSE;
                }
                xsqlc_sb_append(sb, "{\"type\":\"blob\",\"base64\":\"");
                if (p->len > 0) {
                    append_base64(sb, (const unsigned char *)p->data, p->len);
                }
                xsqlc_sb_append(sb, "\"}");
                break;
            }
            default:
                set_out_err(out_error, "unsupported bound parameter type");
                return XSQL_ERROR;
        }
        if (xsqlc_sb_oom(sb)) {
            set_out_err(out_error, "out of memory");
            return XSQL_NO_MEMORY;
        }
    }
    xsqlc_sb_putc(sb, ']');
    if (xsqlc_sb_oom(sb)) {
        set_out_err(out_error, "out of memory");
        return XSQL_NO_MEMORY;
    }
    return XSQL_OK;
}

int xsql_encode_query_parameters(const xsql_param *params, size_t count,
                                 char **out_json, char **out_error) {
    if (out_json) *out_json = NULL;
    if (out_error) *out_error = NULL;
    if (!out_json || (count > 0 && !params)) {
        set_out_err(out_error, "invalid arguments");
        return XSQL_MISUSE;
    }
    xsqlc_strbuf sb;
    xsqlc_sb_init(&sb);
    int rc = append_encoded_params(&sb, params, count, out_error);
    if (rc != XSQL_OK) {
        xsqlc_sb_free(&sb);
        return rc;
    }
    *out_json = xsqlc_sb_detach(&sb);
    if (!*out_json) {
        set_out_err(out_error, "out of memory");
        return XSQL_NO_MEMORY;
    }
    return XSQL_OK;
}

void xsql_free_query_parameters(xsql_param *params, size_t count) {
    if (!params) {
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        if ((params[i].type == XSQL_PARAM_TEXT ||
             params[i].type == XSQL_PARAM_BLOB) &&
            params[i].data) {
            xsqlc_free((void *)(uintptr_t)params[i].data);
        }
    }
    xsqlc_free(params);
}

int xsqlc_decode_query_parameters_jval(const xsqlc_jval *arr,
                                       xsql_param **out_params,
                                       size_t *out_count,
                                       char **out_error) {
    if (out_params) *out_params = NULL;
    if (out_count) *out_count = 0;
    if (out_error) *out_error = NULL;
    if (!arr || arr->type != XSQLC_JARR) {
        set_out_err(out_error, "Bound query params must be a JSON array");
        return XSQL_ERROR;
    }
    size_t n = arr->nitems;
    if (n == 0) {
        return XSQL_OK;
    }
    size_t bytes = 0;
    if (!xsqlc_mul_ok(n, sizeof(xsql_param), &bytes)) {
        set_out_err(out_error, "out of memory");
        return XSQL_NO_MEMORY;
    }
    xsql_param *params = (xsql_param *)xsqlc_malloc(bytes);
    if (!params) {
        set_out_err(out_error, "out of memory");
        return XSQL_NO_MEMORY;
    }
    memset(params, 0, bytes);

    for (size_t i = 0; i < n; ++i) {
        const xsqlc_jval *item = arr->items[i];
        if (!item || item->type != XSQLC_JOBJ) {
            xsql_free_query_parameters(params, i);
            set_out_err(out_error, "Bound query parameter must be an object");
            return XSQL_ERROR;
        }
        const xsqlc_jval *type_v = xsqlc_json_member(item, "type");
        if (!type_v || type_v->type != XSQLC_JSTR) {
            xsql_free_query_parameters(params, i);
            set_out_err(out_error,
                        "Bound query parameter requires a string type");
            return XSQL_ERROR;
        }
        const char *kind = type_v->str ? type_v->str : "";
        if (strcmp(kind, "null") == 0) {
            if (item->nmembers != 1) {
                xsql_free_query_parameters(params, i);
                set_out_err(out_error,
                            "Null parameter cannot have extra fields");
                return XSQL_ERROR;
            }
            params[i].type = XSQL_PARAM_NULL;
        } else if (strcmp(kind, "int64") == 0) {
            const xsqlc_jval *val = xsqlc_json_member(item, "value");
            int64_t parsed = 0;
            if (item->nmembers != 2 || !val || val->type != XSQLC_JSTR ||
                !parse_strict_int64(val->str ? val->str : "", val->strlen,
                                    &parsed)) {
                xsql_free_query_parameters(params, i);
                set_out_err(out_error, "Invalid int64 bound query parameter");
                return XSQL_ERROR;
            }
            params[i].type = XSQL_PARAM_INT64;
            params[i].i64 = parsed;
        } else if (strcmp(kind, "float64") == 0) {
            const xsqlc_jval *val = xsqlc_json_member(item, "value");
            double parsed = 0.0;
            if (item->nmembers != 2 || !val || val->type != XSQLC_JSTR ||
                !parse_strict_float64(val->str ? val->str : "", val->strlen,
                                      &parsed)) {
                xsql_free_query_parameters(params, i);
                set_out_err(out_error, "Invalid float64 bound query parameter");
                return XSQL_ERROR;
            }
            params[i].type = XSQL_PARAM_DOUBLE;
            params[i].f64 = parsed;
        } else if (strcmp(kind, "text") == 0) {
            const xsqlc_jval *val = xsqlc_json_member(item, "value");
            if (item->nmembers != 2 || !val || val->type != XSQLC_JSTR) {
                xsql_free_query_parameters(params, i);
                set_out_err(out_error,
                            "Text parameter requires a string value");
                return XSQL_ERROR;
            }
            char *copy = (char *)xsqlc_malloc(val->strlen + 1);
            if (!copy) {
                xsql_free_query_parameters(params, i);
                set_out_err(out_error, "out of memory");
                return XSQL_NO_MEMORY;
            }
            if (val->strlen > 0 && val->str) {
                memcpy(copy, val->str, val->strlen);
            }
            copy[val->strlen] = '\0';
            params[i].type = XSQL_PARAM_TEXT;
            params[i].data = copy;
            params[i].len = val->strlen;
        } else if (strcmp(kind, "blob") == 0) {
            const xsqlc_jval *val = xsqlc_json_member(item, "base64");
            if (item->nmembers != 2 || !val || val->type != XSQLC_JSTR) {
                xsql_free_query_parameters(params, i);
                set_out_err(out_error,
                            "Blob parameter requires a canonical base64 string");
                return XSQL_ERROR;
            }
            unsigned char *raw = NULL;
            size_t raw_len = 0;
            int brc = decode_canonical_base64(
                val->str ? val->str : "", val->strlen, &raw, &raw_len);
            if (brc != XSQL_OK) {
                xsql_free_query_parameters(params, i);
                set_out_err(out_error, brc == XSQL_NO_MEMORY
                                           ? "out of memory"
                                           : "Invalid base64 bound query parameter");
                return brc;
            }
            params[i].type = XSQL_PARAM_BLOB;
            params[i].data = raw;
            params[i].len = raw_len;
        } else {
            xsql_free_query_parameters(params, i);
            set_out_err(out_error, "Unsupported bound query parameter type");
            return XSQL_ERROR;
        }
    }

    *out_params = params;
    *out_count = n;
    return XSQL_OK;
}

int xsql_decode_query_parameters(const char *json, xsql_param **out_params,
                                 size_t *out_count, char **out_error) {
    if (out_params) *out_params = NULL;
    if (out_count) *out_count = 0;
    if (out_error) *out_error = NULL;
    if (!json || !out_params || !out_count) {
        set_out_err(out_error, "invalid arguments");
        return XSQL_MISUSE;
    }
    xsqlc_jval *root = xsqlc_json_parse(json);
    if (!root) {
        set_out_err(out_error, "Malformed JSON parameter array");
        return XSQL_ERROR;
    }
    int rc = xsqlc_decode_query_parameters_jval(root, out_params, out_count,
                                                out_error);
    xsqlc_json_free(root);
    return rc;
}

int xsql_make_bound_query_request(const char *sql, const xsql_param *params,
                                  size_t count,
                                  const xsql_bound_query_request_opts *opts,
                                  char **out_json, char **out_error) {
    if (out_json) *out_json = NULL;
    if (out_error) *out_error = NULL;
    if (!sql || !out_json || (count > 0 && !params)) {
        set_out_err(out_error, "invalid arguments");
        return XSQL_MISUSE;
    }
    const char *expected_source = NULL;
    bool has_include_sql = false;
    bool include_sql = false;
    if (opts) {
        if (opts->struct_size == 0 ||
            opts->struct_size >= offsetof(xsql_bound_query_request_opts,
                                          expected_source) +
                                     sizeof(opts->expected_source)) {
            expected_source = opts->expected_source;
        }
        if (opts->struct_size == 0 ||
            opts->struct_size >=
                offsetof(xsql_bound_query_request_opts, include_sql) +
                    sizeof(opts->include_sql)) {
            has_include_sql = opts->has_include_sql;
            include_sql = opts->include_sql;
        }
    }
    if (expected_source && expected_source[0] == '\0') {
        set_out_err(out_error,
                    "Expected source must be a nonempty opaque string");
        return XSQL_ERROR;
    }
    size_t sql_len = strlen(sql);
    if (!is_valid_utf8((const unsigned char *)sql, sql_len)) {
        set_out_err(out_error, "bound request requires valid UTF-8");
        return XSQL_ERROR;
    }
    size_t expected_source_len = expected_source ? strlen(expected_source) : 0;
    if (expected_source &&
        !is_valid_utf8((const unsigned char *)expected_source,
                       expected_source_len)) {
        set_out_err(out_error, "bound request requires valid UTF-8");
        return XSQL_ERROR;
    }

    xsqlc_strbuf sb;
    xsqlc_sb_init(&sb);
    xsqlc_sb_append(&sb, "{\"protocol\":\"" XSQL_BOUND_QUERY_PROTOCOL
                         "\",\"sql\":");
    xsqlc_json_append_string(&sb, sql, sql_len);
    xsqlc_sb_append(&sb, ",\"params\":");
    int rc = append_encoded_params(&sb, params, count, out_error);
    if (rc != XSQL_OK) {
        xsqlc_sb_free(&sb);
        return rc;
    }
    if (expected_source) {
        xsqlc_sb_append(&sb, ",\"expected_source\":");
        xsqlc_json_append_string(&sb, expected_source, expected_source_len);
    }
    if (has_include_sql) {
        xsqlc_sb_append(&sb, ",\"include_sql\":");
        xsqlc_sb_append(&sb, include_sql ? "true" : "false");
    }
    xsqlc_sb_putc(&sb, '}');
    if (xsqlc_sb_oom(&sb)) {
        xsqlc_sb_free(&sb);
        set_out_err(out_error, "out of memory");
        return XSQL_NO_MEMORY;
    }
    *out_json = xsqlc_sb_detach(&sb);
    if (!*out_json) {
        set_out_err(out_error, "out of memory");
        return XSQL_NO_MEMORY;
    }
    return XSQL_OK;
}
