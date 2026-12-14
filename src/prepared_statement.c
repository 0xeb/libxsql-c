// Copyright (c) 2024-2026 Elias Bachaalany
// SPDX-License-Identifier: LicenseRef-Human-Origin-Source-1.0
//
// This file is licensed under the Human-Origin Source License v1.0.
// See LICENSE.

// prepared_statement.c — experimental pre-allocated result publication carrier.

#include <libxsqlc/prepared_statement.h>

#include "internal/internal.h"
#include "internal/json.h"
#include "internal/strbuf.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

// Internal hooks in statement_extensions.c
bool xsqlc_is_bounded_extension_jval(const xsqlc_jval *v, size_t start_depth,
                                     size_t *out_nodes);
bool xsqlc_statement_extensions_adopt_frozen_state(
    xsql_statement_extensions *ext, xsqlc_prepared_state *state_owned);

typedef struct prepared_plain_entry {
    char  *name;
    char  *json_obj;
    size_t nodes;
} prepared_plain_entry;

typedef struct prepared_slot {
    char                    *name;
    unsigned char           *raw;        // pre-allocated capacity bytes
    char                    *b64;        // pre-allocated 4*((cap+2)/3)+1 bytes
    size_t                   capacity;
    size_t                   used_bytes;
    size_t                   b64_len;
    xsql_prepared_slot_state phase;
    uint64_t                 epoch;
} prepared_slot;

struct xsqlc_prepared_state {
    size_t                       refcount;
    bool                         owner_alive;
    bool                         sealed;
    bool                         exported;
    xsql_prepared_outer_outcome  outer;

    prepared_plain_entry        *plains;
    size_t                       plain_count;
    size_t                       plain_cap;

    prepared_slot               *slots;
    size_t                       slot_count;
    size_t                       slot_cap;
};

typedef struct xsqlc_prepared_state frame_state;

struct xsql_prepared_frame {
    frame_state *state;
};

struct xsql_prepared_writer {
    frame_state *state;
    size_t       index;
    uint64_t     epoch;
};

struct xsql_frozen_extensions {
    frame_state                 *state;
    xsql_prepared_outer_outcome  outcome;
};

static void encode_base64_in_place(const unsigned char *data, size_t len,
                                   char *out, size_t *out_len) {
    static const char tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t i = 0, w = 0;
    while (i + 3 <= len) {
        unsigned int v = ((unsigned int)data[i] << 16) |
                         ((unsigned int)data[i + 1] << 8) |
                         (unsigned int)data[i + 2];
        out[w++] = tbl[(v >> 18) & 63];
        out[w++] = tbl[(v >> 12) & 63];
        out[w++] = tbl[(v >> 6) & 63];
        out[w++] = tbl[v & 63];
        i += 3;
    }
    if (i < len) {
        unsigned int v = (unsigned int)data[i] << 16;
        if (i + 1 < len) {
            v |= (unsigned int)data[i + 1] << 8;
        }
        out[w++] = tbl[(v >> 18) & 63];
        out[w++] = tbl[(v >> 12) & 63];
        out[w++] = (i + 1 < len) ? tbl[(v >> 6) & 63] : '=';
        out[w++] = '=';
    }
    out[w] = '\0';
    *out_len = w;
}

void xsqlc_prepared_state_retain(xsqlc_prepared_state *st) {
    if (st) {
        st->refcount++;
    }
}

void xsqlc_prepared_state_release(xsqlc_prepared_state *st) {
    if (!st) {
        return;
    }
    if (--st->refcount > 0) {
        return;
    }
    for (size_t i = 0; i < st->plain_count; ++i) {
        xsqlc_free(st->plains[i].name);
        xsqlc_free(st->plains[i].json_obj);
    }
    xsqlc_free(st->plains);
    for (size_t i = 0; i < st->slot_count; ++i) {
        xsqlc_free(st->slots[i].name);
        xsqlc_free(st->slots[i].raw);
        xsqlc_free(st->slots[i].b64);
    }
    xsqlc_free(st->slots);
    xsqlc_free(st);
}

bool xsqlc_prepared_state_empty(const xsqlc_prepared_state *st) {
    return !st || (st->plain_count == 0 && st->slot_count == 0);
}

static void state_release(frame_state *st) {
    xsqlc_prepared_state_release(st);
}

static void revoke_slot(prepared_slot *slot) {
    if (slot->phase == XSQL_SLOT_ARMED) {
        slot->phase = XSQL_SLOT_ABORTED_BEFORE_DISPATCH;
        slot->epoch++;
    } else if (slot->phase == XSQL_SLOT_DISPATCH_POSSIBLE) {
        slot->phase = XSQL_SLOT_UNCERTAIN;
        slot->epoch++;
    }
}

static void revoke_all(frame_state *st) {
    for (size_t i = 0; i < st->slot_count; ++i) {
        revoke_slot(&st->slots[i]);
    }
}

static bool find_plain(const frame_state *st, const char *name, size_t *idx) {
    for (size_t i = 0; i < st->plain_count; ++i) {
        if (strcmp(st->plains[i].name, name) == 0) {
            if (idx) *idx = i;
            return true;
        }
    }
    return false;
}

static bool find_slot(const frame_state *st, const char *name, size_t *idx) {
    for (size_t i = 0; i < st->slot_count; ++i) {
        if (strcmp(st->slots[i].name, name) == 0) {
            if (idx) *idx = i;
            return true;
        }
    }
    return false;
}

static size_t digits_of_size(size_t v) {
    size_t d = 1;
    while (v >= 10) {
        v /= 10;
        ++d;
    }
    return d;
}

static size_t slot_worst_case_json_len(size_t capacity) {
    // {"encoding":"base64","used_bytes":<cap>,"data":"<4*((cap+2)/3)>"}
    size_t b64_max = 4 * ((capacity + 2) / 3);
    return strlen("{\"encoding\":\"base64\",\"used_bytes\":,\"data\":\"\"}") +
           digits_of_size(capacity) + b64_max;
}

static int render_state_json(const frame_state *st, xsqlc_strbuf *sb) {
    xsqlc_sb_putc(sb, '{');
    bool first = true;
    for (size_t i = 0; i < st->plain_count; ++i) {
        if (!first) xsqlc_sb_putc(sb, ',');
        first = false;
        xsqlc_json_append_string(sb, st->plains[i].name,
                                 strlen(st->plains[i].name));
        xsqlc_sb_putc(sb, ':');
        xsqlc_sb_append(sb, st->plains[i].json_obj);
    }
    for (size_t i = 0; i < st->slot_count; ++i) {
        const prepared_slot *sl = &st->slots[i];
        if (!first) xsqlc_sb_putc(sb, ',');
        first = false;
        xsqlc_json_append_string(sb, sl->name, strlen(sl->name));
        xsqlc_sb_append(sb, ":{\"encoding\":\"base64\",\"used_bytes\":");
        xsqlc_sb_append_size(sb, sl->used_bytes);
        xsqlc_sb_append(sb, ",\"data\":\"");
        xsqlc_sb_append_len(sb, sl->b64, sl->b64_len);
        xsqlc_sb_append(sb, "\"}");
    }
    xsqlc_sb_putc(sb, '}');
    return xsqlc_sb_oom(sb) ? XSQL_NO_MEMORY : XSQL_OK;
}

char *xsqlc_prepared_state_to_json(const xsqlc_prepared_state *st) {
    if (!st) {
        return NULL;
    }
    xsqlc_strbuf sb;
    xsqlc_sb_init(&sb);
    if (render_state_json(st, &sb) != XSQL_OK) {
        xsqlc_sb_free(&sb);
        return NULL;
    }
    return xsqlc_sb_detach(&sb);
}

// Compute worst-case total bytes & nodes if adding/replacing an entry or slot.
static bool check_budget(const frame_state *st,
                         const char *override_plain_name,
                         const char *override_plain_json,
                         size_t override_plain_nodes,
                         const char *new_slot_name,
                         size_t new_slot_capacity) {
    size_t total_ns = st->plain_count + st->slot_count;
    size_t total_nodes = 1;  // root object
    size_t total_bytes = 2;  // "{}"
    bool first = true;
    bool replaced_plain = false;

    for (size_t i = 0; i < st->plain_count; ++i) {
        const char *k = st->plains[i].name;
        const char *v = st->plains[i].json_obj;
        size_t nodes = st->plains[i].nodes;
        if (override_plain_name && strcmp(k, override_plain_name) == 0) {
            v = override_plain_json;
            nodes = override_plain_nodes;
            replaced_plain = true;
        }
        size_t entry_bytes = (first ? 0 : 1) + (strlen(k) + 2) + 1 + strlen(v);
        first = false;
        if (entry_bytes > XSQL_STATEMENT_EXTENSIONS_MAX_BYTES - total_bytes) {
            return false;
        }
        total_bytes += entry_bytes;
        total_nodes += nodes;
    }
    if (override_plain_name && !replaced_plain) {
        ++total_ns;
        size_t entry_bytes = (first ? 0 : 1) +
                             (strlen(override_plain_name) + 2) + 1 +
                             strlen(override_plain_json);
        first = false;
        if (entry_bytes > XSQL_STATEMENT_EXTENSIONS_MAX_BYTES - total_bytes) {
            return false;
        }
        total_bytes += entry_bytes;
        total_nodes += override_plain_nodes;
    }
    for (size_t i = 0; i < st->slot_count; ++i) {
        size_t entry_bytes = (first ? 0 : 1) + (strlen(st->slots[i].name) + 2) +
                             1 + slot_worst_case_json_len(st->slots[i].capacity);
        first = false;
        if (entry_bytes > XSQL_STATEMENT_EXTENSIONS_MAX_BYTES - total_bytes) {
            return false;
        }
        total_bytes += entry_bytes;
        total_nodes += 4;  // slot object + 3 scalar values
    }
    if (new_slot_name) {
        ++total_ns;
        size_t entry_bytes = (first ? 0 : 1) + (strlen(new_slot_name) + 2) + 1 +
                             slot_worst_case_json_len(new_slot_capacity);
        if (entry_bytes > XSQL_STATEMENT_EXTENSIONS_MAX_BYTES - total_bytes) {
            return false;
        }
        total_bytes += entry_bytes;
        total_nodes += 4;
    }

    return total_ns <= XSQL_STATEMENT_EXTENSIONS_MAX_NAMESPACES &&
           total_nodes <= XSQL_STATEMENT_EXTENSIONS_MAX_NODES &&
           total_bytes <= XSQL_STATEMENT_EXTENSIONS_MAX_BYTES;
}

xsql_prepared_frame *xsql_prepared_frame_new(void) {
    xsql_prepared_frame *f = (xsql_prepared_frame *)xsqlc_malloc(sizeof(*f));
    if (!f) {
        return NULL;
    }
    f->state = NULL;
    return f;
}

void xsql_prepared_frame_free(xsql_prepared_frame *frame) {
    if (!frame) {
        return;
    }
    if (frame->state) {
        revoke_all(frame->state);
        frame->state->owner_alive = false;
        state_release(frame->state);
    }
    xsqlc_free(frame);
}

xsql_prepared_status xsql_prepared_frame_initialize(
    xsql_prepared_frame *frame,
    const xsql_statement_extensions *baseline) {
    if (!frame) {
        return XSQL_PREPARED_UNINITIALIZED;
    }
    if (frame->state != NULL) {
        return XSQL_PREPARED_INVALID_STATE;
    }
    frame_state *st = (frame_state *)xsqlc_malloc(sizeof(*st));
    if (!st) {
        return XSQL_PREPARED_ALLOCATION_FAILURE;
    }
    memset(st, 0, sizeof(*st));
    st->refcount = 1;
    st->owner_alive = true;
    st->outer = XSQL_OUTER_READY;

    if (baseline && !xsql_statement_extensions_empty(baseline)) {
        char *raw = xsql_statement_extensions_to_json(baseline);
        if (!raw) {
            state_release(st);
            return XSQL_PREPARED_ALLOCATION_FAILURE;
        }
        xsqlc_jval *root = xsqlc_json_parse(raw);
        xsqlc_free(raw);
        if (!root || root->type != XSQLC_JOBJ) {
            xsqlc_json_free(root);
            state_release(st);
            return XSQL_PREPARED_INVALID_VALUE;
        }
        frame->state = st;
        for (size_t i = 0; i < root->nmembers; ++i) {
            xsqlc_strbuf sb;
            xsqlc_sb_init(&sb);
            xsqlc_json_dump(root->vals[i], &sb);
            char *vjson = xsqlc_sb_oom(&sb) ? NULL : xsqlc_sb_detach(&sb);
            xsqlc_sb_free(&sb);
            if (!vjson) {
                xsqlc_json_free(root);
                frame->state = NULL;
                state_release(st);
                return XSQL_PREPARED_ALLOCATION_FAILURE;
            }
            xsql_prepared_status s =
                xsql_prepared_frame_set_json(frame, root->keys[i], vjson);
            xsqlc_free(vjson);
            if (s != XSQL_PREPARED_OK) {
                xsqlc_json_free(root);
                frame->state = NULL;
                state_release(st);
                return s;
            }
        }
        xsqlc_json_free(root);
        return XSQL_PREPARED_OK;
    }

    frame->state = st;
    return XSQL_PREPARED_OK;
}

xsql_prepared_status xsql_prepared_frame_set_json(xsql_prepared_frame *frame,
                                                  const char *name,
                                                  const char *json_object) {
    if (!frame || !frame->state) {
        return XSQL_PREPARED_UNINITIALIZED;
    }
    frame_state *st = frame->state;
    if (st->sealed) {
        return XSQL_PREPARED_SEALED;
    }
    if (!name || !xsql_is_valid_extension_name(name)) {
        return XSQL_PREPARED_AGGREGATE_LIMIT;
    }
    if (!json_object) {
        return XSQL_PREPARED_INVALID_VALUE;
    }
    if (find_slot(st, name, NULL)) {
        return XSQL_PREPARED_DUPLICATE_NAMESPACE;
    }
    xsqlc_jval *parsed = xsqlc_json_parse(json_object);
    if (!parsed || parsed->type != XSQLC_JOBJ) {
        xsqlc_json_free(parsed);
        return XSQL_PREPARED_INVALID_VALUE;
    }
    size_t nodes = 0;
    if (!xsqlc_is_bounded_extension_jval(parsed, 2, &nodes)) {
        xsqlc_json_free(parsed);
        return XSQL_PREPARED_AGGREGATE_LIMIT;
    }
    xsqlc_strbuf sb;
    xsqlc_sb_init(&sb);
    xsqlc_json_dump(parsed, &sb);
    xsqlc_json_free(parsed);
    char *compact = xsqlc_sb_oom(&sb) ? NULL : xsqlc_sb_detach(&sb);
    xsqlc_sb_free(&sb);
    if (!compact) {
        return XSQL_PREPARED_ALLOCATION_FAILURE;
    }
    if (!check_budget(st, name, compact, nodes, NULL, 0)) {
        xsqlc_free(compact);
        return XSQL_PREPARED_AGGREGATE_LIMIT;
    }

    size_t idx = 0;
    if (find_plain(st, name, &idx)) {
        xsqlc_free(st->plains[idx].json_obj);
        st->plains[idx].json_obj = compact;
        st->plains[idx].nodes = nodes;
        return XSQL_PREPARED_OK;
    }
    if (st->plain_count == st->plain_cap) {
        size_t ncap = st->plain_cap ? st->plain_cap * 2 : 4;
        prepared_plain_entry *grown = (prepared_plain_entry *)xsqlc_realloc(
            st->plains, ncap * sizeof(*grown));
        if (!grown) {
            xsqlc_free(compact);
            return XSQL_PREPARED_ALLOCATION_FAILURE;
        }
        st->plains = grown;
        st->plain_cap = ncap;
    }
    char *ndup = xsqlc_strdup(name);
    if (!ndup) {
        xsqlc_free(compact);
        return XSQL_PREPARED_ALLOCATION_FAILURE;
    }
    st->plains[st->plain_count].name = ndup;
    st->plains[st->plain_count].json_obj = compact;
    st->plains[st->plain_count].nodes = nodes;
    st->plain_count++;
    return XSQL_PREPARED_OK;
}

xsql_prepared_status xsql_prepared_frame_prepare_opaque(
    xsql_prepared_frame *frame,
    const char *name,
    size_t capacity,
    const unsigned char *initial,
    size_t initial_len) {
    if (!frame || !frame->state) {
        return XSQL_PREPARED_UNINITIALIZED;
    }
    frame_state *st = frame->state;
    if (st->sealed) {
        return XSQL_PREPARED_SEALED;
    }
    if (!name || !xsql_is_valid_extension_name(name)) {
        return XSQL_PREPARED_AGGREGATE_LIMIT;
    }
    if (!initial && initial_len > 0) {
        return XSQL_PREPARED_INVALID_BYTES;
    }
    if (initial_len > capacity ||
        capacity > XSQL_STATEMENT_EXTENSIONS_MAX_BYTES) {
        return XSQL_PREPARED_CAPACITY_EXCEEDED;
    }
    if (find_plain(st, name, NULL) || find_slot(st, name, NULL)) {
        return XSQL_PREPARED_DUPLICATE_NAMESPACE;
    }
    if (!check_budget(st, NULL, NULL, 0, name, capacity)) {
        return XSQL_PREPARED_AGGREGATE_LIMIT;
    }

    if (st->slot_count == st->slot_cap) {
        size_t ncap = st->slot_cap ? st->slot_cap * 2 : 4;
        prepared_slot *grown =
            (prepared_slot *)xsqlc_realloc(st->slots, ncap * sizeof(*grown));
        if (!grown) {
            return XSQL_PREPARED_ALLOCATION_FAILURE;
        }
        st->slots = grown;
        st->slot_cap = ncap;
    }

    size_t b64_cap = 4 * ((capacity + 2) / 3) + 1;
    char *ndup = xsqlc_strdup(name);
    unsigned char *raw = (unsigned char *)xsqlc_malloc(capacity ? capacity : 1);
    char *b64 = (char *)xsqlc_malloc(b64_cap);
    if (!ndup || !raw || !b64) {
        xsqlc_free(ndup);
        xsqlc_free(raw);
        xsqlc_free(b64);
        return XSQL_PREPARED_ALLOCATION_FAILURE;
    }
    memset(raw, 0, capacity ? capacity : 1);
    if (initial_len > 0) {
        memcpy(raw, initial, initial_len);
    }
    size_t b64_len = 0;
    encode_base64_in_place(raw, capacity, b64, &b64_len);

    prepared_slot *sl = &st->slots[st->slot_count++];
    sl->name = ndup;
    sl->raw = raw;
    sl->b64 = b64;
    sl->capacity = capacity;
    sl->used_bytes = initial_len;
    sl->b64_len = b64_len;
    sl->phase = XSQL_SLOT_PREPARED;
    sl->epoch = 1;
    return XSQL_PREPARED_OK;
}

xsql_prepared_status xsql_prepared_frame_arm(xsql_prepared_frame *frame,
                                             const char *name,
                                             xsql_prepared_writer *writer) {
    if (!frame || !frame->state) {
        return XSQL_PREPARED_UNINITIALIZED;
    }
    if (!name || !writer) {
        return XSQL_PREPARED_INVALID_VALUE;
    }
    frame_state *st = frame->state;
    if (st->outer != XSQL_OUTER_READY && st->outer != XSQL_OUTER_RUNNING) {
        return XSQL_PREPARED_INVALID_STATE;
    }
    if (writer->state != NULL) {
        return XSQL_PREPARED_WRITER_IN_USE;
    }
    size_t idx = 0;
    if (!find_slot(st, name, &idx)) {
        return XSQL_PREPARED_INVALID_VALUE;
    }
    prepared_slot *sl = &st->slots[idx];
    if (sl->phase != XSQL_SLOT_PREPARED) {
        return XSQL_PREPARED_INVALID_STATE;
    }
    xsqlc_prepared_state_retain(st);
    writer->state = st;
    writer->index = idx;
    writer->epoch = sl->epoch;
    st->sealed = true;
    sl->phase = XSQL_SLOT_ARMED;
    return XSQL_PREPARED_OK;
}

xsql_prepared_status xsql_prepared_frame_run(xsql_prepared_frame *frame,
                                             xsql_prepared_run_fn fn,
                                             void *user) {
    if (!frame || !frame->state) {
        return XSQL_PREPARED_UNINITIALIZED;
    }
    frame_state *st = frame->state;
    if (!fn || !st->sealed || st->outer != XSQL_OUTER_READY) {
        return XSQL_PREPARED_INVALID_STATE;
    }
    st->outer = XSQL_OUTER_RUNNING;
    bool ok = fn(frame, user);
    st->outer = ok ? XSQL_OUTER_SUCCESS : XSQL_OUTER_SQL_ERROR;
    revoke_all(st);
    return XSQL_PREPARED_OK;
}

xsql_prepared_status xsql_prepared_frame_freeze(xsql_prepared_frame *frame,
                                                xsql_frozen_extensions *out) {
    if (!frame || !frame->state) {
        return XSQL_PREPARED_UNINITIALIZED;
    }
    frame_state *st = frame->state;
    if (!out || !st->sealed || st->exported || out->state != NULL ||
        st->outer == XSQL_OUTER_READY || st->outer == XSQL_OUTER_RUNNING) {
        return XSQL_PREPARED_INVALID_STATE;
    }
    // Zero-allocation post-dispatch freeze: retain the already-revoked state.
    xsqlc_prepared_state_retain(st);
    out->state = st;
    out->outcome = st->outer;
    st->exported = true;
    return XSQL_PREPARED_OK;
}

xsql_prepared_slot_state xsql_prepared_frame_slot_state(
    const xsql_prepared_frame *frame, const char *name) {
    if (!frame || !frame->state || !name) {
        return XSQL_SLOT_MISSING;
    }
    size_t idx = 0;
    if (!find_slot(frame->state, name, &idx)) {
        return XSQL_SLOT_MISSING;
    }
    return frame->state->slots[idx].phase;
}

xsql_prepared_outer_outcome xsql_prepared_frame_outcome(
    const xsql_prepared_frame *frame) {
    return (frame && frame->state) ? frame->state->outer : XSQL_OUTER_READY;
}

char *xsql_prepared_frame_extensions_to_json(const xsql_prepared_frame *frame) {
    if (!frame || !frame->state) {
        return NULL;
    }
    xsqlc_strbuf sb;
    xsqlc_sb_init(&sb);
    if (render_state_json(frame->state, &sb) != XSQL_OK) {
        xsqlc_sb_free(&sb);
        return NULL;
    }
    return xsqlc_sb_detach(&sb);
}

// ---------------------------------------------------------------------------
// Writer (zero allocation post-arm)
// ---------------------------------------------------------------------------

xsql_prepared_writer *xsql_prepared_writer_new(void) {
    xsql_prepared_writer *w = (xsql_prepared_writer *)xsqlc_malloc(sizeof(*w));
    if (!w) {
        return NULL;
    }
    memset(w, 0, sizeof(*w));
    return w;
}

static prepared_slot *active_writer_slot(xsql_prepared_writer *w) {
    if (!w || !w->state || !w->state->owner_alive ||
        w->index >= w->state->slot_count) {
        return NULL;
    }
    prepared_slot *sl = &w->state->slots[w->index];
    if (sl->epoch != w->epoch ||
        (sl->phase != XSQL_SLOT_ARMED &&
         sl->phase != XSQL_SLOT_DISPATCH_POSSIBLE)) {
        return NULL;
    }
    return sl;
}

void xsql_prepared_writer_free(xsql_prepared_writer *writer) {
    if (!writer) {
        return;
    }
    (void)xsql_prepared_writer_abort(writer);
    state_release(writer->state);
    xsqlc_free(writer);
}

xsql_prepared_status xsql_prepared_writer_begin_dispatch(
    xsql_prepared_writer *writer) {
    prepared_slot *sl = active_writer_slot(writer);
    if (!sl) {
        return XSQL_PREPARED_REVOKED;
    }
    if (sl->phase != XSQL_SLOT_ARMED) {
        return XSQL_PREPARED_INVALID_STATE;
    }
    sl->phase = XSQL_SLOT_DISPATCH_POSSIBLE;
    return XSQL_PREPARED_OK;
}

xsql_prepared_status xsql_prepared_writer_publish(xsql_prepared_writer *writer,
                                                  const unsigned char *data,
                                                  size_t len) {
    prepared_slot *sl = active_writer_slot(writer);
    if (!sl) {
        return XSQL_PREPARED_REVOKED;
    }
    if (!data && len > 0) {
        return XSQL_PREPARED_INVALID_BYTES;
    }
    if (len > sl->capacity) {
        return XSQL_PREPARED_CAPACITY_EXCEEDED;
    }
    if (len > 0) {
        memmove(sl->raw, data, len);
    }
    if (len < sl->capacity) {
        memset(sl->raw + len, 0, sl->capacity - len);
    }
    sl->used_bytes = len;
    encode_base64_in_place(sl->raw, sl->capacity, sl->b64, &sl->b64_len);
    return XSQL_PREPARED_OK;
}

xsql_prepared_status xsql_prepared_writer_finish(xsql_prepared_writer *writer) {
    prepared_slot *sl = active_writer_slot(writer);
    if (!sl) {
        return XSQL_PREPARED_REVOKED;
    }
    sl->phase = XSQL_SLOT_FINISHED;
    sl->epoch++;
    return XSQL_PREPARED_OK;
}

xsql_prepared_status xsql_prepared_writer_abort(xsql_prepared_writer *writer) {
    prepared_slot *sl = active_writer_slot(writer);
    if (!sl) {
        return XSQL_PREPARED_REVOKED;
    }
    revoke_slot(sl);
    return XSQL_PREPARED_OK;
}

// ---------------------------------------------------------------------------
// Frozen extensions & adoption
// ---------------------------------------------------------------------------

xsql_frozen_extensions *xsql_frozen_extensions_new(void) {
    xsql_frozen_extensions *f =
        (xsql_frozen_extensions *)xsqlc_malloc(sizeof(*f));
    if (!f) {
        return NULL;
    }
    f->state = NULL;
    f->outcome = XSQL_OUTER_READY;
    return f;
}

void xsql_frozen_extensions_free(xsql_frozen_extensions *frozen) {
    if (!frozen) {
        return;
    }
    state_release(frozen->state);
    xsqlc_free(frozen);
}

bool xsql_frozen_extensions_empty(const xsql_frozen_extensions *frozen) {
    return !frozen || frozen->state == NULL;
}

xsql_prepared_outer_outcome xsql_frozen_extensions_outcome(
    const xsql_frozen_extensions *frozen) {
    return (frozen && frozen->state) ? frozen->outcome : XSQL_OUTER_READY;
}

char *xsql_frozen_extensions_to_json(const xsql_frozen_extensions *frozen) {
    if (!frozen || !frozen->state) {
        return NULL;
    }
    return xsqlc_prepared_state_to_json(frozen->state);
}

xsql_prepared_status xsql_adopt_frozen_extensions(
    xsql_statement_extensions *destination,
    xsql_frozen_extensions *source) {
    if (!destination || !source || !source->state) {
        return XSQL_PREPARED_INVALID_STATE;
    }
    if (!xsqlc_statement_extensions_adopt_frozen_state(destination,
                                                       source->state)) {
        return XSQL_PREPARED_INVALID_STATE;
    }
    source->state = NULL;
    source->outcome = XSQL_OUTER_READY;
    return XSQL_PREPARED_OK;
}
