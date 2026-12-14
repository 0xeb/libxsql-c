// Copyright (c) 2024-2026 Elias Bachaalany
// SPDX-License-Identifier: LicenseRef-Human-Origin-Source-1.0
//
// This file is licensed under the Human-Origin Source License v1.0.
// See LICENSE.

// statement_extensions.c — validated bounded provider metadata bag.

#include <libxsqlc/statement_extensions.h>

#include "internal/internal.h"
#include "internal/json.h"
#include "internal/strbuf.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct xsqlc_ext_entry {
    char *name;
    char *json_obj;   // canonical compact JSON object "{...}"
    size_t nodes;     // pre-counted JSON node count for this namespace object
} xsqlc_ext_entry;

struct xsql_statement_extensions {
    xsqlc_ext_entry      *entries;
    size_t                count;
    size_t                cap;
    xsqlc_prepared_state *frozen_state;  // non-NULL => immutable adopted frozen payload
};

static void set_out_err(char **out_error, const char *msg) {
    if (out_error) {
        *out_error = xsqlc_strdup(msg ? msg : "statement extensions error");
    }
}

static bool is_ascii_letter(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

bool xsql_is_valid_extension_name(const char *name) {
    if (!name || name[0] == '\0') {
        return false;
    }
    size_t len = strlen(name);
    if (len > 128 || !is_ascii_letter((unsigned char)name[0])) {
        return false;
    }
    size_t version = len;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)name[i];
        if (!is_ascii_letter(c) && !(c >= '0' && c <= '9') &&
            c != '_' && c != '-' && c != '.') {
            return false;
        }
        if (c == '.' && i + 1 < len && name[i + 1] == 'v') {
            version = i;
        }
    }
    if (version == len || version + 2 >= len ||
        name[version + 2] < '1' || name[version + 2] > '9') {
        return false;
    }
    for (size_t i = version + 3; i < len; ++i) {
        if (name[i] < '0' || name[i] > '9') {
            return false;
        }
    }
    return true;
}

static bool check_bounded_jval(const xsqlc_jval *v, size_t depth,
                               size_t *nodes, size_t *bytes) {
    if (!v || depth > XSQL_STATEMENT_EXTENSIONS_MAX_DEPTH) {
        return false;
    }
    if (*nodes >= XSQL_STATEMENT_EXTENSIONS_MAX_NODES) {
        return false;
    }
    ++(*nodes);
    switch (v->type) {
        case XSQLC_JNULL:
        case XSQLC_JBOOL:
            return true;
        case XSQLC_JNUM:
            return isfinite(v->num);
        case XSQLC_JSTR:
            if (v->strlen > XSQL_STATEMENT_EXTENSIONS_MAX_BYTES - *bytes) {
                return false;
            }
            *bytes += v->strlen;
            return true;
        case XSQLC_JARR:
            for (size_t i = 0; i < v->nitems; ++i) {
                if (!check_bounded_jval(v->items[i], depth + 1, nodes, bytes)) {
                    return false;
                }
            }
            return true;
        case XSQLC_JOBJ:
            for (size_t i = 0; i < v->nmembers; ++i) {
                size_t klen = v->keys[i] ? strlen(v->keys[i]) : 0;
                if (klen > XSQL_STATEMENT_EXTENSIONS_MAX_BYTES - *bytes) {
                    return false;
                }
                *bytes += klen;
                if (!check_bounded_jval(v->vals[i], depth + 1, nodes, bytes)) {
                    return false;
                }
            }
            return true;
    }
    return false;
}

bool xsqlc_is_bounded_extension_jval(const xsqlc_jval *v, size_t start_depth,
                                     size_t *out_nodes) {
    size_t nodes = 0, bytes = 0;
    if (!check_bounded_jval(v, start_depth, &nodes, &bytes)) {
        return false;
    }
    if (out_nodes) {
        *out_nodes = nodes;
    }
    return true;
}

xsql_statement_extensions *xsql_statement_extensions_new(void) {
    xsql_statement_extensions *ext =
        (xsql_statement_extensions *)xsqlc_malloc(sizeof(*ext));
    if (!ext) {
        return NULL;
    }
    memset(ext, 0, sizeof(*ext));
    return ext;
}

void xsql_statement_extensions_free(xsql_statement_extensions *ext) {
    if (!ext) {
        return;
    }
    for (size_t i = 0; i < ext->count; ++i) {
        xsqlc_free(ext->entries[i].name);
        xsqlc_free(ext->entries[i].json_obj);
    }
    xsqlc_free(ext->entries);
    xsqlc_prepared_state_release(ext->frozen_state);
    xsqlc_free(ext);
}

bool xsql_statement_extensions_empty(const xsql_statement_extensions *ext) {
    if (!ext) {
        return true;
    }
    if (ext->frozen_state) {
        return xsqlc_prepared_state_empty(ext->frozen_state);
    }
    return ext->count == 0;
}

bool xsql_statement_extensions_is_frozen(const xsql_statement_extensions *ext) {
    return ext && ext->frozen_state != NULL;
}

static int render_entries_with_override(const xsql_statement_extensions *ext,
                                        const char *override_name,
                                        const char *override_json,
                                        xsqlc_strbuf *sb) {
    xsqlc_sb_putc(sb, '{');
    bool first = true;
    bool replaced = false;
    for (size_t i = 0; i < ext->count; ++i) {
        if (!first) xsqlc_sb_putc(sb, ',');
        first = false;
        xsqlc_json_append_string(sb, ext->entries[i].name,
                                 strlen(ext->entries[i].name));
        xsqlc_sb_putc(sb, ':');
        if (override_name && strcmp(ext->entries[i].name, override_name) == 0) {
            xsqlc_sb_append(sb, override_json);
            replaced = true;
        } else {
            xsqlc_sb_append(sb, ext->entries[i].json_obj);
        }
    }
    if (override_name && !replaced) {
        if (!first) xsqlc_sb_putc(sb, ',');
        xsqlc_json_append_string(sb, override_name, strlen(override_name));
        xsqlc_sb_putc(sb, ':');
        xsqlc_sb_append(sb, override_json);
    }
    xsqlc_sb_putc(sb, '}');
    return xsqlc_sb_oom(sb) ? XSQL_NO_MEMORY : XSQL_OK;
}

int xsqlc_statement_extensions_set_jval(xsql_statement_extensions *ext,
                                        const char *name,
                                        const xsqlc_jval *val,
                                        char **out_error) {
    if (out_error) *out_error = NULL;
    if (!ext || !name || !val) {
        set_out_err(out_error, "statement extensions invalid arguments");
        return XSQL_MISUSE;
    }
    if (ext->frozen_state) {
        set_out_err(out_error, "statement extensions are frozen");
        return XSQL_ERROR;
    }
    if (!xsql_is_valid_extension_name(name)) {
        set_out_err(out_error, "statement extensions invalid namespace name");
        return XSQL_ERROR;
    }
    if (val->type != XSQLC_JOBJ) {
        set_out_err(out_error, "statement extensions value must be a JSON object");
        return XSQL_ERROR;
    }
    size_t existing = ext->count;
    size_t total_nodes = 1;  // root object
    for (size_t i = 0; i < ext->count; ++i) {
        if (strcmp(ext->entries[i].name, name) == 0) {
            existing = i;
        } else {
            total_nodes += ext->entries[i].nodes;
        }
    }
    if (existing == ext->count &&
        ext->count >= XSQL_STATEMENT_EXTENSIONS_MAX_NAMESPACES) {
        set_out_err(out_error, "statement extensions exceed namespace limit");
        return XSQL_ERROR;
    }
    size_t val_nodes = 0;
    if (!xsqlc_is_bounded_extension_jval(val, 2, &val_nodes) ||
        total_nodes + val_nodes > XSQL_STATEMENT_EXTENSIONS_MAX_NODES) {
        set_out_err(out_error,
                    "statement extensions exceed depth/node limits or contain non-JSON values");
        return XSQL_ERROR;
    }

    xsqlc_strbuf val_sb;
    xsqlc_sb_init(&val_sb);
    xsqlc_json_dump(val, &val_sb);
    if (xsqlc_sb_oom(&val_sb)) {
        xsqlc_sb_free(&val_sb);
        set_out_err(out_error, "out of memory");
        return XSQL_NO_MEMORY;
    }
    char *val_json = xsqlc_sb_detach(&val_sb);
    if (!val_json) {
        set_out_err(out_error, "out of memory");
        return XSQL_NO_MEMORY;
    }

    xsqlc_strbuf total_sb;
    xsqlc_sb_init(&total_sb);
    int rrc = render_entries_with_override(ext, name, val_json, &total_sb);
    size_t total_len = total_sb.len;
    xsqlc_sb_free(&total_sb);
    if (rrc != XSQL_OK) {
        xsqlc_free(val_json);
        set_out_err(out_error, "out of memory");
        return XSQL_NO_MEMORY;
    }
    if (total_len > XSQL_STATEMENT_EXTENSIONS_MAX_BYTES) {
        xsqlc_free(val_json);
        set_out_err(out_error,
                    "statement extensions exceed size/complexity limit");
        return XSQL_ERROR;
    }

    if (existing < ext->count) {
        xsqlc_free(ext->entries[existing].json_obj);
        ext->entries[existing].json_obj = val_json;
        ext->entries[existing].nodes = val_nodes;
        return XSQL_OK;
    }

    if (ext->count == ext->cap) {
        size_t ncap = ext->cap ? ext->cap * 2 : 4;
        size_t bytes = 0;
        if (!xsqlc_mul_ok(ncap, sizeof(*ext->entries), &bytes)) {
            xsqlc_free(val_json);
            set_out_err(out_error, "out of memory");
            return XSQL_NO_MEMORY;
        }
        xsqlc_ext_entry *grown =
            (xsqlc_ext_entry *)xsqlc_realloc(ext->entries, bytes);
        if (!grown) {
            xsqlc_free(val_json);
            set_out_err(out_error, "out of memory");
            return XSQL_NO_MEMORY;
        }
        ext->entries = grown;
        ext->cap = ncap;
    }
    char *name_dup = xsqlc_strdup(name);
    if (!name_dup) {
        xsqlc_free(val_json);
        set_out_err(out_error, "out of memory");
        return XSQL_NO_MEMORY;
    }
    ext->entries[ext->count].name = name_dup;
    ext->entries[ext->count].json_obj = val_json;
    ext->entries[ext->count].nodes = val_nodes;
    ext->count++;
    return XSQL_OK;
}

int xsql_statement_extensions_set_json(xsql_statement_extensions *ext,
                                       const char *name,
                                       const char *json_object,
                                       char **out_error) {
    if (out_error) *out_error = NULL;
    if (!ext || !name || !json_object) {
        set_out_err(out_error, "statement extensions invalid arguments");
        return XSQL_MISUSE;
    }
    xsqlc_jval *parsed = xsqlc_json_parse(json_object);
    if (!parsed) {
        set_out_err(out_error, "statement extensions invalid JSON");
        return XSQL_ERROR;
    }
    int rc = xsqlc_statement_extensions_set_jval(ext, name, parsed, out_error);
    xsqlc_json_free(parsed);
    return rc;
}

bool xsqlc_statement_extensions_adopt_frozen_state(
    xsql_statement_extensions *ext, xsqlc_prepared_state *state_owned) {
    if (!ext || !state_owned) {
        return false;
    }
    if (ext->frozen_state != NULL || ext->count != 0) {
        return false;
    }
    ext->frozen_state = state_owned;
    return true;
}

char *xsql_statement_extensions_to_json(const xsql_statement_extensions *ext) {
    if (!ext) {
        return xsqlc_strdup("{}");
    }
    if (ext->frozen_state) {
        return xsqlc_prepared_state_to_json(ext->frozen_state);
    }
    xsqlc_strbuf sb;
    xsqlc_sb_init(&sb);
    if (render_entries_with_override(ext, NULL, NULL, &sb) != XSQL_OK) {
        xsqlc_sb_free(&sb);
        return NULL;
    }
    return xsqlc_sb_detach(&sb);
}

int xsql_statement_extensions_copy(const xsql_statement_extensions *src,
                                   xsql_statement_extensions **out) {
    if (!out) {
        return XSQL_MISUSE;
    }
    *out = NULL;
    xsql_statement_extensions *dst = xsql_statement_extensions_new();
    if (!dst) {
        return XSQL_NO_MEMORY;
    }
    if (!src) {
        *out = dst;
        return XSQL_OK;
    }
    if (src->frozen_state) {
        xsqlc_prepared_state_retain(src->frozen_state);
        dst->frozen_state = src->frozen_state;
        *out = dst;
        return XSQL_OK;
    }
    if (src->count > 0) {
        dst->entries = (xsqlc_ext_entry *)xsqlc_malloc(
            src->count * sizeof(*dst->entries));
        if (!dst->entries) {
            xsql_statement_extensions_free(dst);
            return XSQL_NO_MEMORY;
        }
        dst->cap = src->count;
        for (size_t i = 0; i < src->count; ++i) {
            dst->entries[i].name = xsqlc_strdup(src->entries[i].name);
            dst->entries[i].json_obj = xsqlc_strdup(src->entries[i].json_obj);
            dst->entries[i].nodes = src->entries[i].nodes;
            if (!dst->entries[i].name || !dst->entries[i].json_obj) {
                dst->count = i + 1;
                xsql_statement_extensions_free(dst);
                return XSQL_NO_MEMORY;
            }
            dst->count = i + 1;
        }
    }
    *out = dst;
    return XSQL_OK;
}
