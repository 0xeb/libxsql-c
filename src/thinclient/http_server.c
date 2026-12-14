// Copyright (c) 2024-2026 Elias Bachaalany
// SPDX-License-Identifier: LicenseRef-Human-Origin-Source-1.0
//
// This file is licensed under the Human-Origin Source License v1.0.
// See LICENSE.
//
// http_server.c — the consolidated thin-client HTTP query server over the
// vendored civetweb transport. Serves GET / (A4
// uppercased landing), GET /help, POST /query (executor precedence + queue /
// serialize modes + ?format=json|jsonl|text|csv|tsv + X-XSQL-Stream chunked
// streaming + X-XSQL-Timeout), GET /status (A5 RFC 7386 merge), POST /cancel,
// POST /shutdown.
// A13 (port 0 -> random [8100,8999]) and A17 (callback error handling: a
// callback that returns an error / leaves no body yields a JSON error envelope
// rather than an empty or malformed response) live here too. Note: pure C has no
// exception/panic mechanism, so a callback that crashes cannot be caught — A17
// only covers a callback that returns cleanly without producing a body.
//
// The POSIX feature macro must precede every include (monotonic clock, same
// discipline as result.c / thread_shim.c).

#if !defined(_WIN32)
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200809L
#  endif
#endif

#include "libxsqlc/http_server.h"
#include "libxsqlc/clipboard.h"

#include "thinclient/http_internal.h"
#ifdef XSQLC_HAS_GZIP
#  include "thinclient/gzip.h"
#endif

#include "internal/internal.h"
#include "internal/strbuf.h"
#include "internal/json.h"
#include "internal/statement_sql.h"
#include "internal/thread_shim.h"
#include "libxsqlc/bound_query.h"
#include "libxsqlc/format.h"
#include "libxsqlc/script.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int xsqlc_decode_query_parameters_jval(const xsqlc_jval *arr,
                                       xsql_param **out_params,
                                       size_t *out_count,
                                       char **out_error);

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <time.h>
#endif

#include "civetweb.h"

// ===========================================================================
// Small utilities
// ===========================================================================

static long long mono_now_ms(void) {
#if defined(_WIN32)
    LARGE_INTEGER freq, ctr;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&ctr);
    if (freq.QuadPart == 0) {
        return 0;
    }
    return (long long)(ctr.QuadPart * 1000 / freq.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}

static void sleep_ms(int ms) {
#if defined(_WIN32)
    Sleep((DWORD)ms);
#else
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
#endif
}

static bool is_loopback(const char *addr) {
    if (!addr || addr[0] == '\0') {
        return true;  // default bind is 127.0.0.1
    }
    return strncmp(addr, "127.", 4) == 0 || strcmp(addr, "::1") == 0 ||
           strcmp(addr, "localhost") == 0;
}

// {"success":false,"error":"<msg>"} as a heap string (NULL on OOM).
static char *json_err(const char *msg) {
    xsqlc_strbuf sb;
    xsqlc_sb_init(&sb);
    xsqlc_sb_append(&sb, "{\"success\":false,\"error\":");
    xsqlc_json_append_string(&sb, msg, strlen(msg));
    xsqlc_sb_putc(&sb, '}');
    if (xsqlc_sb_oom(&sb)) {
        xsqlc_sb_free(&sb);
        return NULL;
    }
    return xsqlc_sb_detach(&sb);
}

static char *json_err_hint(const char *msg, const char *hint) {
    xsqlc_strbuf sb;
    xsqlc_sb_init(&sb);
    xsqlc_sb_append(&sb, "{\"success\":false,\"error\":");
    xsqlc_json_append_string(&sb, msg, strlen(msg));
    xsqlc_sb_append(&sb, ",\"hint\":");
    xsqlc_json_append_string(&sb, hint, strlen(hint));
    xsqlc_sb_putc(&sb, '}');
    if (xsqlc_sb_oom(&sb)) {
        xsqlc_sb_free(&sb);
        return NULL;
    }
    return xsqlc_sb_detach(&sb);
}

// ===========================================================================
// Out-sinks (public setters)
// ===========================================================================

struct xsql_http_response {
    char  *body;          // heap; NULL until set
    size_t body_len;
    char  *content_type;  // heap; NULL => default
    int    status;        // default 200
};

struct xsql_http_status_out {
    char *json;  // heap; the object to merge-patch
};

typedef struct buffered_header {
    char *name;
    char *value;
} buffered_header;

struct xsql_http_buffered_response {
    int              status;
    char            *body;
    size_t           body_len;
    char            *content_type;
    buffered_header *headers;
    size_t           header_count;
    size_t           header_cap;
};

void xsql_http_buffered_response_set_status(xsql_http_buffered_response *out,
                                            int status) {
    if (out) {
        out->status = status;
    }
}

static bool has_crlf(const char *s) {
    if (!s) {
        return false;
    }
    for (const char *p = s; *p; ++p) {
        if (*p == '\r' || *p == '\n') {
            return true;
        }
    }
    return false;
}

static bool valid_header_name(const char *s) {
    if (!s || !s[0]) {
        return false;
    }
    for (const char *p = s; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        if (c <= 0x20 || c >= 0x7F || c == ':') {
            return false;
        }
    }
    return true;
}

static bool ascii_ieq(const char *a, const char *b) {
    if (!a || !b) {
        return false;
    }
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb - 'A' + 'a');
        if (ca != cb) {
            return false;
        }
    }
    return *a == '\0' && *b == '\0';
}

void xsql_http_buffered_response_set_body(xsql_http_buffered_response *out,
                                          const char *body, size_t len,
                                          const char *content_type) {
    if (!out || (len != 0 && !body) || len == SIZE_MAX) {
        return;
    }
    if (content_type && has_crlf(content_type)) {
        return;
    }
    char *copy = (char *)xsqlc_malloc(len + 1);
    if (!copy) {
        return;
    }
    if (len && body) {
        memcpy(copy, body, len);
    }
    copy[len] = '\0';
    xsqlc_free(out->body);
    out->body = copy;
    out->body_len = len;
    if (content_type) {
        xsqlc_str_set(&out->content_type, content_type);
    }
}

void xsql_http_buffered_response_set_header(xsql_http_buffered_response *out,
                                            const char *name,
                                            const char *value) {
    if (!out || !valid_header_name(name) || !value || has_crlf(value)) {
        return;
    }
    if (ascii_ieq(name, "Content-Length")) {
        return;
    }
    if (ascii_ieq(name, "Content-Type")) {
        xsqlc_str_set(&out->content_type, value);
        return;
    }
    for (size_t i = 0; i < out->header_count; ++i) {
        if (ascii_ieq(out->headers[i].name, name)) {
            xsqlc_str_set(&out->headers[i].value, value);
            return;
        }
    }
    if (out->header_count == out->header_cap) {
        size_t ncap = out->header_cap ? out->header_cap * 2 : 4;
        buffered_header *grown = (buffered_header *)xsqlc_realloc(
            out->headers, ncap * sizeof(*grown));
        if (!grown) {
            return;
        }
        out->headers = grown;
        out->header_cap = ncap;
    }
    char *nd = xsqlc_strdup(name);
    char *vd = xsqlc_strdup(value);
    if (!nd || !vd) {
        xsqlc_free(nd);
        xsqlc_free(vd);
        return;
    }
    out->headers[out->header_count].name = nd;
    out->headers[out->header_count].value = vd;
    out->header_count++;
}

static void buffered_response_free(xsql_http_buffered_response *r) {
    if (!r) return;
    xsqlc_free(r->body);
    xsqlc_free(r->content_type);
    for (size_t i = 0; i < r->header_count; ++i) {
        xsqlc_free(r->headers[i].name);
        xsqlc_free(r->headers[i].value);
    }
    xsqlc_free(r->headers);
    memset(r, 0, sizeof(*r));
}

void xsql_http_response_set_body(xsql_http_response *out, const char *body,
                                 size_t len, const char *content_type) {
    if (!out) {
        return;
    }
    if ((len != 0 && !body) || len == SIZE_MAX) {
        return;
    }
    char *copy = (char *)xsqlc_malloc(len + 1);
    if (!copy) {
        return;
    }
    if (len && body) {
        memcpy(copy, body, len);
    }
    copy[len] = '\0';
    xsqlc_free(out->body);
    out->body = copy;
    out->body_len = len;
    xsqlc_str_set(&out->content_type, content_type);
}

void xsql_http_response_set_status(xsql_http_response *out, int status) {
    if (out) {
        out->status = status;
    }
}

void xsql_http_status_out_set_json(xsql_http_status_out *out,
                                   const char *json_object) {
    if (out) {
        xsqlc_str_set(&out->json, json_object);
    }
}

static void response_reset(xsql_http_response *r) {
    xsqlc_free(r->body);
    xsqlc_free(r->content_type);
    memset(r, 0, sizeof(*r));
    r->status = 200;
}

// ===========================================================================
// Command queue (use_queue mode)
// ===========================================================================

struct request_cancel {
    xsql_http_server *server;
    unsigned long long epoch;
};

enum admit_result { ADMIT_OK, ADMIT_NOT_RUNNING, ADMIT_QUEUE_FULL, ADMIT_TIMEOUT };

struct pending_command {
    struct pending_command *next;
    char               *sql;            // heap
    bool                use_executor;
    xsql_script_opts    opts;
    char               *result_json;    // legacy query_fn path (heap)
    xsql_script_result *script_result;  // executor path (owned)
    bool                started;        // admission deadline ends here
    bool                completed;
    bool                cancelled;
    enum admit_result   terminal_admission;
    struct request_cancel request_cancel;
    int                 refcount;       // guarded by done_mtx
    xsqlc_mtx          *done_mtx;
    xsqlc_cond         *done_cv;
};

static struct pending_command *cmd_new(const char *sql) {
    struct pending_command *c =
        (struct pending_command *)xsqlc_malloc(sizeof(*c));
    if (!c) {
        return NULL;
    }
    memset(c, 0, sizeof(*c));
    c->refcount = 1;
    c->sql = xsqlc_strdup(sql);
    if (!c->sql || xsqlc_mtx_init(&c->done_mtx) != XSQL_OK ||
        xsqlc_cond_init(&c->done_cv) != XSQL_OK) {
        xsqlc_free(c->sql);
        xsqlc_mtx_destroy(c->done_mtx);
        xsqlc_cond_destroy(c->done_cv);
        xsqlc_free(c);
        return NULL;
    }
    return c;
}

static void cmd_free(struct pending_command *c) {
    xsqlc_mtx_destroy(c->done_mtx);
    xsqlc_cond_destroy(c->done_cv);
    xsqlc_free(c->sql);
    xsqlc_free(c->result_json);
    xsql_script_result_free(c->script_result);
    xsqlc_free(c);
}

static void cmd_retain(struct pending_command *c) {
    xsqlc_mtx_lock(c->done_mtx);
    ++c->refcount;
    xsqlc_mtx_unlock(c->done_mtx);
}

static void cmd_release(struct pending_command *c) {
    xsqlc_mtx_lock(c->done_mtx);
    int n = --c->refcount;
    xsqlc_mtx_unlock(c->done_mtx);
    if (n == 0) {
        cmd_free(c);
    }
}

// ===========================================================================
// Server
// ===========================================================================

struct xsql_http_server {
    // Deep-copied config.
    char *tool_name;
    char *help_text;
    char *bind_address;
    char *auth_token;  // NULL/"" => no auth
    int   port_config;
    bool  allow_insecure_no_auth;
    bool  status_requires_auth;

    xsql_http_script_executor_fn script_executor;
    void                        *script_executor_user;
    xsql_script_executor_fn      statement_executor;
    void                        *statement_executor_user;
    xsql_http_query_fn           query_fn;
    void                        *query_fn_user;
    xsql_http_status_fn          status_fn;
    void                        *status_fn_user;

    xsql_http_status_field *status_fields;  // deep-copied
    size_t                  nstatus_fields;

    xsql_http_route *routes;  // deep-copied
    size_t           nroutes;

    int    queue_admission_timeout_ms;
    size_t max_queue;
    xsql_http_timeout_fn   queue_admission_timeout_fn;
    void                  *queue_admission_timeout_fn_user;
    xsql_http_max_queue_fn max_queue_fn;
    void                  *max_queue_fn_user;

    bool use_queue;
    bool serialize_requests;
    size_t max_request_body_bytes;  // 0 => XSQLC_HTTP_MAX_BODY_BYTES
    bool bound_parameters;
    bool expected_source;
    xsql_http_prepare_buffered_recovery_fn prepare_buffered_response_recovery;
    void                                  *prepare_buffered_response_recovery_user;

    // Runtime.
    struct mg_context *ctx;      // NULL when stopped
    int                port;     // bound port (0 when stopped)
    bool               running;
    xsqlc_mtx         *state_mtx;
    xsqlc_mtx         *lifecycle_mtx;  // serializes start() and stop()

    // Command queue.
    xsqlc_mtx              *queue_mtx;
    xsqlc_cond             *queue_cv;
    struct pending_command *q_head;
    struct pending_command *q_tail;
    size_t                  q_len;
    bool                    processing;

    // Serialize gate.
    xsqlc_mtx  *ser_mtx;
    xsqlc_cond *ser_cv;
    bool        ser_busy;
    size_t      ser_waiting;

    // Detached /shutdown latch.
    xsqlc_mtx  *latch_mtx;
    xsqlc_cond *latch_cv;
    size_t      shutdown_inflight;

    // In-flight request-handler barrier: stop() waits (bounded) for handlers to
    // finish flushing before mg_stop() tears their sockets down, so a drained
    // queued request delivers its "HTTP server stopped" envelope rather than a
    // bare connection drop.
    xsqlc_mtx  *inflight_mtx;
    xsqlc_cond *inflight_cv;
    size_t      inflight;

    // Cooperative cancellation epoch. Every query snapshots it; POST /cancel
    // increments it, so newly queued requests cannot clear an older request's
    // cancellation state.
    xsqlc_mtx         *cancel_mtx;
    unsigned long long cancel_epoch;

    xsql_http_interrupt_fn interrupt_fn;
    void                  *interrupt_user;

    // POST /cancel downstream hook (ABI-growth; NULL when absent or legacy size).
    xsql_http_cancel_fn cancel_fn;
    void               *cancel_user;

    // Chunked-response executor (ABI-growth; NULL when absent or legacy size).
    xsql_http_stream_executor_fn stream_executor;
    void                        *stream_user;
};

// True when a caller's config (sized by struct_size) covers `field`. A zero or
// legacy struct_size leaves every later field at its default.
#define XSQLC_CFG_HAS(cfg, field)                                   \
    ((cfg)->struct_size >= offsetof(xsql_http_server_config, field) + \
                               sizeof((cfg)->field))

static unsigned long long cancel_epoch_snapshot(xsql_http_server *s) {
    xsqlc_mtx_lock(s->cancel_mtx);
    unsigned long long epoch = s->cancel_epoch;
    xsqlc_mtx_unlock(s->cancel_mtx);
    return epoch;
}

static int request_should_cancel(void *user) {
    struct request_cancel *request = (struct request_cancel *)user;
    if (!request || !request->server) {
        return 0;
    }
    return cancel_epoch_snapshot(request->server) != request->epoch;
}

static bool server_running(xsql_http_server *s) {
    xsqlc_mtx_lock(s->state_mtx);
    bool r = s->running;
    xsqlc_mtx_unlock(s->state_mtx);
    return r;
}

// Build a failed script_result carrying `msg` (via the canonical error envelope).
static xsql_script_result *make_error_script_result(const char *msg) {
    char *j = json_err(msg);
    xsql_script_result *r = NULL;
    if (j) {
        xsql_script_result_from_json(j, &r);
        xsqlc_free(j);
    }
    if (!r) {
        xsql_script_result_from_json(
            "{\"success\":false,\"error\":\"error\"}", &r);
    }
    return r;
}

// Run the legacy query_fn into a heap JSON string (A17: fall back to an error
// envelope if the callback returned without setting a body).
static char *invoke_query_fn(xsql_http_server *s, const char *sql) {
    xsql_http_response resp;
    memset(&resp, 0, sizeof(resp));
    resp.status = 200;
    s->query_fn(sql, &resp, s->query_fn_user);
    char *json;
    if (resp.body) {
        json = resp.body;
        resp.body = NULL;  // take ownership
    } else {
        json = json_err("thinclient query callback returned no result body");
    }
    response_reset(&resp);
    return json;
}

// ---- queue admission -------------------------------------------------------

static int admission_http_status(enum admit_result admission) {
    switch (admission) {
        case ADMIT_NOT_RUNNING:
        case ADMIT_QUEUE_FULL:
            return 503;
        case ADMIT_TIMEOUT:
            return 408;
        case ADMIT_OK:
        default:
            return 200;
    }
}

static enum admit_result admit_and_wait(xsql_http_server *s,
                                        struct pending_command *cmd) {
    if (!server_running(s)) {
        return ADMIT_NOT_RUNNING;
    }

    int timeout_ms = s->queue_admission_timeout_ms;
    if (s->queue_admission_timeout_fn) {
        timeout_ms = s->queue_admission_timeout_fn(s->queue_admission_timeout_fn_user);
    }
    if (timeout_ms < 0) {
        timeout_ms = 0;
    }

    xsqlc_mtx_lock(s->queue_mtx);
    size_t max_q = s->max_queue;
    if (s->max_queue_fn) {
        max_q = s->max_queue_fn(s->max_queue_fn_user);
    }
    size_t outstanding = s->q_len + (s->processing ? 1u : 0u);
    if (max_q > 0 && outstanding >= max_q) {
        xsqlc_mtx_unlock(s->queue_mtx);
        return ADMIT_QUEUE_FULL;
    }
    // Enqueue (queue holds a ref).
    cmd_retain(cmd);
    cmd->next = NULL;
    if (s->q_tail) {
        s->q_tail->next = cmd;
    } else {
        s->q_head = cmd;
    }
    s->q_tail = cmd;
    ++s->q_len;
    xsqlc_mtx_unlock(s->queue_mtx);
    xsqlc_cond_signal(s->queue_cv);

    // Wait only until the owner starts it under the admission deadline. Once
    // started, execution may legitimately run longer than that deadline.
    xsqlc_mtx_lock(cmd->done_mtx);
    if (timeout_ms == 0) {
        // Unbounded admission wait, but poll every 200ms so a server stop can
        // break the loop: at shutdown the owner thread stops dequeuing, and a
        // command already dequeued (so past drain_pending's reach) but never
        // completed would otherwise hang here forever. server_running() flips to
        // false under xsql_http_server_stop(), which then broadcasts done_cv-side
        // waiters via the drain path; the poll interval bounds the worst case.
        while (!cmd->completed && !cmd->started) {
            if (!server_running(s)) {
                cmd->cancelled = true;  // worker must skip an abandoned request
                xsqlc_mtx_unlock(cmd->done_mtx);
                return ADMIT_NOT_RUNNING;
            }
            xsqlc_cond_wait_for(cmd->done_cv, cmd->done_mtx, 200);
        }
    } else {
        long long deadline = mono_now_ms() + timeout_ms;
        while (!cmd->completed && !cmd->started) {
            long long rem = deadline - mono_now_ms();
            if (rem <= 0) {
                break;
            }
            xsqlc_cond_wait_for(cmd->done_cv, cmd->done_mtx, (int)rem);
        }
        if (!cmd->completed && !cmd->started) {
            cmd->cancelled = true;  // worker must skip an abandoned request
            xsqlc_mtx_unlock(cmd->done_mtx);
            return ADMIT_TIMEOUT;
        }
    }
    while (!cmd->completed) {
        xsqlc_cond_wait_for(cmd->done_cv, cmd->done_mtx, 200);
    }
    enum admit_result result = cmd->terminal_admission;
    xsqlc_mtx_unlock(cmd->done_mtx);
    return result;
}

static char *queue_and_wait(xsql_http_server *s, const char *sql,
                            enum admit_result *admission) {
    *admission = ADMIT_OK;
    struct pending_command *cmd = cmd_new(sql);
    if (!cmd) {
        return json_err("Out of memory");
    }
    char *json = NULL;
    *admission = admit_and_wait(s, cmd);
    switch (*admission) {
        case ADMIT_NOT_RUNNING:
            xsqlc_mtx_lock(cmd->done_mtx);
            json = cmd->result_json;
            cmd->result_json = NULL;
            xsqlc_mtx_unlock(cmd->done_mtx);
            if (!json) {
                json = json_err("Server not running");
            }
            break;
        case ADMIT_QUEUE_FULL:
            json = json_err_hint("Queue full",
                                 "Reduce concurrency or increase max_queue");
            break;
        case ADMIT_TIMEOUT:
            json = json_err_hint(
                "Request timed out while waiting in queue",
                "Reduce concurrency or increase queue_admission_timeout_ms");
            break;
        case ADMIT_OK:
            xsqlc_mtx_lock(cmd->done_mtx);
            json = cmd->result_json;
            cmd->result_json = NULL;
            xsqlc_mtx_unlock(cmd->done_mtx);
            break;
    }
    cmd_release(cmd);
    return json;
}

static xsql_script_result *queue_and_wait_script(xsql_http_server *s,
                                                  const char *sql,
                                                  const xsql_script_opts *opts,
                                                  enum admit_result *admission) {
    *admission = ADMIT_OK;
    struct pending_command *cmd = cmd_new(sql);
    if (!cmd) {
        return make_error_script_result("Out of memory");
    }
    cmd->use_executor = true;
    cmd->opts = *opts;
    if (opts->should_cancel == request_should_cancel &&
        opts->should_cancel_user) {
        cmd->request_cancel =
            *(const struct request_cancel *)opts->should_cancel_user;
        cmd->opts.should_cancel_user = &cmd->request_cancel;
    }
    xsql_script_result *r = NULL;
    *admission = admit_and_wait(s, cmd);
    switch (*admission) {
        case ADMIT_NOT_RUNNING:
            xsqlc_mtx_lock(cmd->done_mtx);
            r = cmd->script_result;
            cmd->script_result = NULL;
            xsqlc_mtx_unlock(cmd->done_mtx);
            if (!r) {
                r = make_error_script_result("Server not running");
            }
            break;
        case ADMIT_QUEUE_FULL:
            r = make_error_script_result("Queue full");
            break;
        case ADMIT_TIMEOUT:
            r = make_error_script_result("Request timed out while waiting in queue");
            break;
        case ADMIT_OK:
            xsqlc_mtx_lock(cmd->done_mtx);
            r = cmd->script_result;
            cmd->script_result = NULL;
            xsqlc_mtx_unlock(cmd->done_mtx);
            break;
    }
    cmd_release(cmd);
    return r;
}

static bool process_one_internal(xsql_http_server *s, int timeout_ms) {
    struct pending_command *cmd = NULL;
    xsqlc_mtx_lock(s->queue_mtx);
    if (timeout_ms > 0 && s->q_head == NULL) {
        xsqlc_cond_wait_for(s->queue_cv, s->queue_mtx, timeout_ms);
    }
    if (s->q_head) {
        cmd = s->q_head;
        s->q_head = cmd->next;
        if (!s->q_head) {
            s->q_tail = NULL;
        }
        --s->q_len;
        s->processing = true;  // count in-flight toward max_queue
    }
    xsqlc_mtx_unlock(s->queue_mtx);

    if (!cmd) {
        return false;
    }

    xsqlc_mtx_lock(cmd->done_mtx);
    cmd->started = true;
    bool skip = cmd->cancelled || cmd->completed;
    xsqlc_mtx_unlock(cmd->done_mtx);
    xsqlc_cond_broadcast(cmd->done_cv);

    if (!skip) {
        // D5 note (C++ F14): "arm the /cancel epoch at execution start" is N/A
        // here — /cancel returns 409 for the statement executor (handle_cancel),
        // and the whole-script executor (the only one /cancel drives) has no queue
        // path (xsql_http_server_new rejects script_executor + use_queue). So a
        // queued command's epoch never advances and cannot be spuriously cancelled.
        if (cmd->use_executor && s->statement_executor) {
            xsql_script_result *r = NULL;
            xsql_run_script(cmd->sql, s->statement_executor,
                            s->statement_executor_user, &cmd->opts, &r);
            cmd->script_result = r;
        } else if (s->query_fn) {
            cmd->result_json = invoke_query_fn(s, cmd->sql);
        } else {
            cmd->result_json = json_err("No query handler");
        }
        xsqlc_mtx_lock(cmd->done_mtx);
        cmd->completed = true;
        xsqlc_mtx_unlock(cmd->done_mtx);
        xsqlc_cond_signal(cmd->done_cv);
    }

    xsqlc_mtx_lock(s->queue_mtx);
    s->processing = false;
    xsqlc_mtx_unlock(s->queue_mtx);

    cmd_release(cmd);  // release the queue's ref
    return true;
}

static void drain_pending(xsql_http_server *s, const char *message) {
    struct pending_command *head;
    xsqlc_mtx_lock(s->queue_mtx);
    head = s->q_head;
    s->q_head = NULL;
    s->q_tail = NULL;
    s->q_len = 0;
    xsqlc_mtx_unlock(s->queue_mtx);

    while (head) {
        struct pending_command *cmd = head;
        head = head->next;
        xsqlc_mtx_lock(cmd->done_mtx);
        if (!cmd->completed) {
            if (cmd->use_executor) {
                cmd->script_result = make_error_script_result(message);
            } else {
                cmd->result_json = json_err(message);
            }
            cmd->terminal_admission = ADMIT_NOT_RUNNING;
            cmd->completed = true;
        }
        xsqlc_mtx_unlock(cmd->done_mtx);
        xsqlc_cond_signal(cmd->done_cv);
        cmd_release(cmd);  // release the queue's ref
    }
}

// ---- serialize gate --------------------------------------------------------

enum gate_result { GATE_OK, GATE_FULL, GATE_TIMEOUT };

static enum gate_result gate_acquire(xsql_http_server *s, int timeout_ms,
                                     size_t max_q) {
    xsqlc_mtx_lock(s->ser_mtx);
    ++s->ser_waiting;
    size_t now_pending = s->ser_waiting;
    if (max_q > 0 && now_pending > max_q) {
        --s->ser_waiting;
        xsqlc_mtx_unlock(s->ser_mtx);
        return GATE_FULL;
    }
    if (timeout_ms == 0) {
        while (s->ser_busy) {
            xsqlc_cond_wait_for(s->ser_cv, s->ser_mtx, 0);
        }
    } else {
        long long deadline = mono_now_ms() + timeout_ms;
        while (s->ser_busy) {
            long long rem = deadline - mono_now_ms();
            if (rem <= 0) {
                --s->ser_waiting;
                xsqlc_mtx_unlock(s->ser_mtx);
                return GATE_TIMEOUT;
            }
            xsqlc_cond_wait_for(s->ser_cv, s->ser_mtx, (int)rem);
        }
    }
    s->ser_busy = true;
    xsqlc_mtx_unlock(s->ser_mtx);
    return GATE_OK;
}

static void gate_release(xsql_http_server *s) {
    xsqlc_mtx_lock(s->ser_mtx);
    s->ser_busy = false;
    if (s->ser_waiting > 0) {
        --s->ser_waiting;
    }
    xsqlc_cond_signal(s->ser_cv);
    xsqlc_mtx_unlock(s->ser_mtx);
}

// ===========================================================================
// HTTP response helpers
// ===========================================================================

#ifdef XSQLC_HAS_GZIP
// Whether this response gets gzip'd: the client asked for it and the media type
// is compressible (xsqlc_http_can_compress).
static bool wants_gzip(struct mg_connection *conn, const char *ctype) {
    return xsqlc_http_accepts_gzip(mg_get_header(conn, "Accept-Encoding")) &&
           xsqlc_http_can_compress(ctype);
}
#endif

static void send_response(struct mg_connection *conn, int status,
                          const char *ctype, const char *body, size_t len) {
    const char *reason = mg_get_response_code_text(conn, status);
    ctype = ctype ? ctype : "text/plain";
#ifdef XSQLC_HAS_GZIP
    // Every route compresses the same way, as httplib does for the C++ server.
    // An empty body stays uncompressed; an allocation failure falls back to the
    // plain body rather than failing the response.
    if (len && body && wants_gzip(conn, ctype)) {
        size_t zlen = 0;
        char *z = xsqlc_gzip_buffer(body, len, &zlen);
        if (z) {
            mg_printf(conn,
                      "HTTP/1.1 %d %s\r\n"
                      "Content-Type: %s\r\n"
                      "Content-Encoding: gzip\r\n"
                      "Vary: Accept-Encoding\r\n"
                      "Content-Length: %zu\r\n"
                      "\r\n",
                      status, reason ? reason : "", ctype, zlen);
            mg_write(conn, z, zlen);
            xsqlc_free(z);
            return;
        }
    }
#endif
    // Frame the body strictly by Content-Length: keep-alive is on, so the next
    // response on this connection starts right after these bytes. (No
    // "Connection: close" either: it makes some clients read until EOF and wait
    // out civetweb's graceful-close discard-read.)
    mg_printf(conn,
              "HTTP/1.1 %d %s\r\n"
              "Content-Type: %s\r\n"
              "Content-Length: %zu\r\n"
              "\r\n",
              status, reason ? reason : "", ctype ? ctype : "text/plain", len);
    if (len && body) {
        mg_write(conn, body, len);
    }
}

static void send_json(struct mg_connection *conn, int status, const char *json) {
    send_response(conn, status, "application/json", json, json ? strlen(json) : 0);
}

static void send_json_err(struct mg_connection *conn, int status,
                          const char *msg) {
    char *j = json_err(msg);
    if (j) {
        send_json(conn, status, j);
        xsqlc_free(j);
    } else {
        send_json(conn, status, "{\"success\":false,\"error\":\"error\"}");
    }
}

static void send_json_coded_err(struct mg_connection *conn, int status,
                                const char *code, const char *msg) {
    xsqlc_strbuf sb;
    xsqlc_sb_init(&sb);
    xsqlc_sb_append(&sb, "{\"success\":false,\"code\":");
    xsqlc_json_append_string(&sb, code ? code : "error",
                             code ? strlen(code) : 5);
    xsqlc_sb_append(&sb, ",\"error\":");
    xsqlc_json_append_string(&sb, msg ? msg : "error", msg ? strlen(msg) : 5);
    xsqlc_sb_putc(&sb, '}');
    if (!xsqlc_sb_oom(&sb)) {
        send_json(conn, status, xsqlc_sb_cstr(&sb));
    } else {
        send_json(conn, status, "{\"success\":false,\"error\":\"error\"}");
    }
    xsqlc_sb_free(&sb);
}

static void send_buffered_response(struct mg_connection *conn,
                                   const xsql_http_buffered_response *r) {
    int status = r->status > 0 ? r->status : 200;
    const char *reason = mg_get_response_code_text(conn, status);
    const char *ctype =
        (r->content_type && !has_crlf(r->content_type)) ? r->content_type
                                                        : "application/json";
    xsqlc_strbuf hdr;
    xsqlc_sb_init(&hdr);
    xsqlc_sb_printf(&hdr,
                    "HTTP/1.1 %d %s\r\n"
                    "Content-Type: %s\r\n"
                    "Content-Length: %zu\r\n",
                    status, reason ? reason : "", ctype, r->body_len);
    for (size_t i = 0; i < r->header_count; ++i) {
        const char *hn = r->headers[i].name;
        const char *hv = r->headers[i].value;
        if (!valid_header_name(hn) || !hv || has_crlf(hv) ||
            ascii_ieq(hn, "Content-Type") ||
            ascii_ieq(hn, "Content-Length")) {
            continue;
        }
        xsqlc_sb_append(&hdr, hn);
        xsqlc_sb_append_len(&hdr, ": ", 2);
        xsqlc_sb_append(&hdr, hv);
        xsqlc_sb_append_len(&hdr, "\r\n", 2);
    }
    xsqlc_sb_append_len(&hdr, "\r\n", 2);
    if (!xsqlc_sb_oom(&hdr)) {
        mg_write(conn, xsqlc_sb_cstr(&hdr), hdr.len);
        if (r->body_len && r->body) {
            mg_write(conn, r->body, r->body_len);
        }
    } else {
        static const char k_oom_resp[] =
            "HTTP/1.1 500 Internal Server Error\r\n"
            "Content-Type: application/json\r\n"
            "Content-Length: 41\r\n"
            "\r\n"
            "{\"success\":false,\"error\":\"Out of memory\"}";
        mg_write(conn, k_oom_resp, sizeof(k_oom_resp) - 1);
    }
    xsqlc_sb_free(&hdr);
}

static bool script_result_elapsed_finite(const xsql_script_result *r) {
    if (!r || !isfinite(xsql_script_result_elapsed_ms_total(r))) {
        return false;
    }
    size_t n = xsql_script_result_count(r);
    for (size_t i = 0; i < n; ++i) {
        const xsql_script_statement *st = xsql_script_result_statement(r, i);
        if (st && !isfinite(xsql_script_statement_elapsed_ms(st))) {
            return false;
        }
    }
    return true;
}

static void send_formatted(struct mg_connection *conn,
                           const xsql_script_result *r, const char *format,
                           bool include_sql) {
    char *out;
    const char *ctype;
    if (strcmp(format, "text") == 0) {
        out = xsql_script_result_to_text(r);
        ctype = "text/plain";
    } else if (strcmp(format, "csv") == 0) {
        out = xsql_script_result_to_csv(r);
        ctype = "text/csv";
    } else if (strcmp(format, "tsv") == 0) {
        out = xsql_script_result_to_tsv(r);
        ctype = "text/tab-separated-values";
    } else if (strcmp(format, "jsonl") == 0) {
        out = xsql_script_result_to_jsonl(r);
        ctype = "application/x-ndjson";
    } else {
        out = xsql_script_result_to_json(r, include_sql);
        ctype = "application/json";
    }
    if (out) {
        send_response(conn, 200, ctype, out, strlen(out));
        xsqlc_free(out);
    } else {
        send_json_err(conn, 500, "Out of memory");
    }
}

// ===========================================================================
// Endpoint handlers
// ===========================================================================

// Constant-time token comparison, mirroring the C++
// xsql::thinclient::detail::timing_safe_equal. strcmp short-circuits on the first
// differing byte, turning an authenticated endpoint into a remote timing oracle
// for the secret's matching prefix; accumulate over the presented token's full
// length instead. The secret's LENGTH is not concealed (a length mismatch is
// unequal), only prefix-match timing.
static bool timing_safe_equal(const char *presented, const char *expected) {
    size_t plen = strlen(presented);
    size_t elen = strlen(expected);
    unsigned char acc = (plen == elen) ? 0u : 1u;
    for (size_t i = 0; i < plen; ++i) {
        unsigned char e =
            elen ? (unsigned char)expected[i % elen] : 0u;
        acc = (unsigned char)(acc | ((unsigned char)presented[i] ^ e));
    }
    return acc == 0;
}

static bool check_auth(xsql_http_server *s, struct mg_connection *conn) {
    if (!s->auth_token || s->auth_token[0] == '\0') {
        return true;
    }
    const char *token = "";
    const char *xtok = mg_get_header(conn, "X-XSQL-Token");
    if (xtok) {
        token = xtok;
    } else {
        const char *auth = mg_get_header(conn, "Authorization");
        if (auth && strncmp(auth, "Bearer ", 7) == 0) {
            token = auth + 7;
        }
    }
    if (timing_safe_equal(token, s->auth_token)) {
        return true;
    }
    send_json(conn, 401, "{\"success\":false,\"error\":\"Unauthorized\"}");
    return false;
}

static void handle_root(xsql_http_server *s, struct mg_connection *conn) {
    xsqlc_strbuf sb;
    xsqlc_sb_init(&sb);
    const char *tool = s->tool_name ? s->tool_name : "";
    for (const char *p = tool; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        if (c >= 'a' && c <= 'z') {
            c = (unsigned char)(c - 'a' + 'A');
        }
        xsqlc_sb_putc(&sb, (char)c);
    }
    // /cancel exists as a route for every config but is a 409 unless the
    // whole-script executor is wired; only advertise what actually works.
    const bool cancel_supported = s->script_executor != NULL;
    xsqlc_sb_append(&sb,
                    " HTTP Server\n\nEndpoints:\n"
                    "  GET  /help     - API documentation\n"
                    "  POST /query    - Execute SQL query\n");
    if (cancel_supported) {
        xsqlc_sb_append(&sb, "  POST /cancel   - Cancel the in-flight query\n");
    }
    xsqlc_sb_append(&sb,
                    "  GET  /status   - Health check\n"
                    "  POST /shutdown - Stop server\n\n"
                    "Example: curl -X POST http://localhost:");
    xsqlc_sb_append_i64(&sb, s->port);
    xsqlc_sb_append(&sb,
                    "/query --data-binary \"SELECT name FROM sqlite_master WHERE "
                    "type='table' LIMIT 10\"\n");
    if (cancel_supported) {
        // -d '' deliberately emits Content-Length: 0; a bodyless POST left
        // unframed makes the server wait for a body boundary.
        xsqlc_sb_append(&sb, "Cancel:  curl -X POST -d '' http://localhost:");
        xsqlc_sb_append_i64(&sb, s->port);
        xsqlc_sb_append(&sb, "/cancel\n");
    }
    if (xsqlc_sb_oom(&sb)) {
        xsqlc_sb_free(&sb);
        send_response(conn, 200, "text/plain", "", 0);
        return;
    }
    send_response(conn, 200, "text/plain", xsqlc_sb_cstr(&sb), sb.len);
    xsqlc_sb_free(&sb);
}

static void handle_status(xsql_http_server *s, struct mg_connection *conn) {
    xsqlc_strbuf sb;
    xsqlc_sb_init(&sb);
    xsqlc_sb_append(&sb, "{\"success\":true,\"status\":\"ok\",\"tool\":");
    xsqlc_json_append_string(&sb, s->tool_name ? s->tool_name : "",
                             s->tool_name ? strlen(s->tool_name) : 0);
    // Static status_fields (string values) merged onto the base first; status_fn
    // is merge-patched on top below, so it can override any of them.
    for (size_t i = 0; i < s->nstatus_fields; ++i) {
        const char *k = s->status_fields[i].key ? s->status_fields[i].key : "";
        const char *v = s->status_fields[i].value ? s->status_fields[i].value : "";
        xsqlc_sb_putc(&sb, ',');
        xsqlc_json_append_string(&sb, k, strlen(k));
        xsqlc_sb_putc(&sb, ':');
        xsqlc_json_append_string(&sb, v, strlen(v));
    }
    xsqlc_sb_putc(&sb, '}');
    if (xsqlc_sb_oom(&sb)) {
        xsqlc_sb_free(&sb);
        send_json_err(conn, 500, "Out of memory");
        return;
    }
    char *base = xsqlc_sb_detach(&sb);
    if (!base) {
        send_json_err(conn, 500, "Out of memory");
        return;
    }

    char *final_json = base;
    if (s->status_fn) {
        xsql_http_status_out out;
        memset(&out, 0, sizeof(out));
        s->status_fn(&out, s->status_fn_user);
        if (out.json) {
            char *merged = NULL;
            if (xsqlc_status_merge_patch(base, out.json, &merged) == XSQL_OK &&
                merged) {
                xsqlc_free(base);
                final_json = merged;
            }
            xsqlc_free(out.json);
        }
    }
    {
        const char *proto_patch =
            (s->bound_parameters && s->script_executor)
                ? "{\"query_protocols\":[\"" XSQL_BOUND_QUERY_PROTOCOL "\"]}"
                : "{\"query_protocols\":[]}";
        char *with_protos = NULL;
        if (xsqlc_status_merge_patch(final_json, proto_patch, &with_protos) ==
                XSQL_OK &&
            with_protos) {
            xsqlc_free(final_json);
            final_json = with_protos;
        }
    }
    send_json(conn, 200, final_json);
    xsqlc_free(final_json);
}

// Hard ceiling on a single request body. A client could otherwise POST an
// arbitrarily large body and force ~2x-peak growth in the accumulation buffer
// (memory-exhaustion DoS). 64 MiB is far above any legitimate SQL payload; over
// the limit the handler returns 413. Compile-time overridable for embedders that
// genuinely need larger bodies.
#ifndef XSQLC_HTTP_MAX_BODY_BYTES
#  define XSQLC_HTTP_MAX_BODY_BYTES ((size_t)64 * 1024 * 1024)
#endif

// Read the full request body into a heap buffer (caller frees with xsqlc_free).
// Returns NULL for an empty body OR any error; the caller disambiguates via the
// out-flags: *out_oom on allocation failure, *out_too_large when the body would
// exceed XSQLC_HTTP_MAX_BODY_BYTES (declared Content-Length or streamed length).
static char *read_body(struct mg_connection *conn,
                       const struct mg_request_info *ri, size_t max_bytes,
                       size_t *out_len, bool *out_oom, bool *out_too_large) {
    if (max_bytes == 0) {
        max_bytes = XSQLC_HTTP_MAX_BODY_BYTES;
    }
    *out_len = 0;
    if (out_oom) {
        *out_oom = false;
    }
    if (out_too_large) {
        *out_too_large = false;
    }
    // Fast reject on a declared Content-Length over the cap (before allocating).
    if (ri && ri->content_length > 0 &&
        (unsigned long long)ri->content_length > (unsigned long long)max_bytes) {
        if (out_too_large) {
            *out_too_large = true;
        }
        return NULL;
    }
    xsqlc_strbuf sb;
    xsqlc_sb_init(&sb);
    char buf[8192];
    int n;
    while ((n = mg_read(conn, buf, sizeof(buf))) > 0) {
        // Guard streamed length too (chunked bodies carry no Content-Length).
        if (sb.len + (size_t)n > max_bytes) {
            xsqlc_sb_free(&sb);
            if (out_too_large) {
                *out_too_large = true;
            }
            return NULL;
        }
        xsqlc_sb_append_len(&sb, buf, (size_t)n);
    }
    if (xsqlc_sb_oom(&sb)) {
        xsqlc_sb_free(&sb);
        if (out_oom) {
            *out_oom = true;
        }
        return NULL;
    }
    *out_len = sb.len;
    if (sb.len == 0) {
        xsqlc_sb_free(&sb);
        return NULL;  // empty body
    }
    return xsqlc_sb_detach(&sb);
}

// Query-parameter lookup results (mg_get_var2's contract, named).
enum param_result { PARAM_FOUND, PARAM_ABSENT, PARAM_TOO_LONG };

static enum param_result lookup_param(const struct mg_request_info *ri,
                                      const char *name, char *buf,
                                      size_t buflen) {
    if (buflen) {
        buf[0] = '\0';
    }
    if (!ri->query_string) {
        return PARAM_ABSENT;
    }
    int r = mg_get_var2(ri->query_string, strlen(ri->query_string), name, buf,
                        buflen, 0);
    if (r >= 0) {
        return PARAM_FOUND;
    }
    if (buflen) {
        buf[0] = '\0';
    }
    return r == -2 ? PARAM_TOO_LONG : PARAM_ABSENT;
}

static bool get_param(const struct mg_request_info *ri, const char *name,
                      char *buf, size_t buflen) {
    return lookup_param(ri, name, buf, buflen) == PARAM_FOUND;
}

static bool is_known_format(const char *format) {
    return strcmp(format, "json") == 0 || strcmp(format, "jsonl") == 0 ||
           strcmp(format, "text") == 0 || strcmp(format, "csv") == 0 ||
           strcmp(format, "tsv") == 0;
}

// `X-XSQL-Timeout: <ms>` -> opts->timeout_ms for every executor (C++ parse_opts).
// Absent, unparseable, or negative leaves the default (0, no limit); a value past
// INT_MAX clamps to INT_MAX, which is what a client sending a huge value means.
static void apply_timeout_header(struct mg_connection *conn,
                                 xsql_script_opts *opts) {
    const char *h = mg_get_header(conn, "X-XSQL-Timeout");
    if (!h) {
        return;
    }
    char *end = NULL;
    errno = 0;
    long long v = strtoll(h, &end, 10);
    if (end == h) {
        return;
    }
    if (errno == ERANGE) {
        if (v > 0) {
            opts->timeout_ms = INT_MAX;
        }
        return;
    }
    if (v >= 0) {
        opts->timeout_ms = v > INT_MAX ? INT_MAX : (int)v;
    }
}

// The client's X-XSQL-Stream opt-in: "1"/"true" selects the JSON envelope,
// "ndjson" one object per line. Returns false when the request does not stream.
static bool stream_requested(struct mg_connection *conn, bool *ndjson) {
    const char *h = mg_get_header(conn, "X-XSQL-Stream");
    *ndjson = h && strcmp(h, "ndjson") == 0;
    return *ndjson || (h && (strcmp(h, "1") == 0 || strcmp(h, "true") == 0));
}

// One chunked-transfer frame per coalesced write. mg_send_chunk takes an
// unsigned int length, so a (theoretical) larger span is framed in pieces; a
// zero-length frame would be the terminator, so it is never sent here.
static bool send_chunk_frames(const char *data, size_t len, void *user) {
    struct mg_connection *conn = (struct mg_connection *)user;
    while (len > 0) {
        unsigned int n = len > 0x40000000u ? 0x40000000u : (unsigned int)len;
        if (mg_send_chunk(conn, data, n) < 0) {
            return false;
        }
        data += n;
        len -= n;
    }
    return true;
}

// Serve a streamed /query: status line + chunked headers, then the executor's
// output through a coalescer, then the terminating chunk. The caller still holds
// the serialize gate, so it covers the whole stream (C++ moves its lock into the
// chunked provider for the same reason).
static void stream_query(xsql_http_server *s, struct mg_connection *conn,
                         const char *sql, const xsql_script_opts *opts,
                         bool ndjson) {
    const char *ctype = ndjson ? "application/x-ndjson" : "application/json";
    // Output chain: executor -> coalescer -> [gzip encoder ->] chunk frames.
    // The gzip encoder sits after the coalescer so it sees 64 KiB batches, not
    // one call per row.
    xsql_stream_sink_fn real_write = send_chunk_frames;
    void *real_user = conn;
#ifdef XSQLC_HAS_GZIP
    xsqlc_gzip *gz = NULL;
    if (wants_gzip(conn, ctype)) {
        if (xsqlc_gzip_new(send_chunk_frames, conn, &gz) != XSQL_OK) {
            send_json_err(conn, 500, "Out of memory");
            return;
        }
        real_write = xsqlc_gzip_sink;
        real_user = gz;
    }
#endif
    xsql_stream_coalescer *co = NULL;
    if (xsql_stream_coalescer_new(real_write, real_user,
                                  XSQL_STREAM_COALESCE_BYTES, &co) != XSQL_OK) {
#ifdef XSQLC_HAS_GZIP
        xsqlc_gzip_free(gz);
#endif
        send_json_err(conn, 500, "Out of memory");
        return;
    }
    const bool gzip = real_write != send_chunk_frames;
    mg_printf(conn,
              "HTTP/1.1 200 OK\r\n"
              "Content-Type: %s\r\n"
              "%s"
              "Transfer-Encoding: chunked\r\n"
              "\r\n",
              ctype,
              gzip ? "Content-Encoding: gzip\r\nVary: Accept-Encoding\r\n" : "");
    s->stream_executor(sql, opts, ndjson, xsql_stream_coalescer_sink, co,
                       s->stream_user);
    bool ok = xsql_stream_coalescer_flush(co);
#ifdef XSQLC_HAS_GZIP
    if (ok && gz) {
        ok = xsqlc_gzip_finish(gz);
    }
#endif
    // The terminating chunk only follows a complete body; a stream that failed
    // part way ends without it, so the client sees a truncated response rather
    // than a short one that looks whole.
    if (ok) {
        mg_write(conn, "0\r\n\r\n", 5);
    }
    xsql_stream_coalescer_free(co);
#ifdef XSQLC_HAS_GZIP
    xsqlc_gzip_free(gz);
#endif
}

static bool is_allowed_bound_key(const char *k) {
    return strcmp(k, "protocol") == 0 || strcmp(k, "sql") == 0 ||
           strcmp(k, "params") == 0 || strcmp(k, "expected_source") == 0 ||
           strcmp(k, "include_sql") == 0 || strcmp(k, "continue_on_error") == 0;
}

static bool send_formatted_bound_or_plain(
    struct mg_connection *conn, const xsql_script_result *r,
    const char *format, bool include_sql, bool bound,
    const char **out_err) {
    *out_err = NULL;
    if (bound && !script_result_elapsed_finite(r)) {
        *out_err = "Bound query result has non-finite elapsed time";
        return false;
    }
    char *out = NULL;
    const char *ctype = "application/json";
    if (strcmp(format, "text") == 0) {
        out = xsql_script_result_to_text(r);
        ctype = "text/plain";
    } else if (strcmp(format, "csv") == 0) {
        out = xsql_script_result_to_csv(r);
        ctype = "text/csv";
    } else if (strcmp(format, "tsv") == 0) {
        out = xsql_script_result_to_tsv(r);
        ctype = "text/tab-separated-values";
    } else if (strcmp(format, "jsonl") == 0) {
        out = xsql_script_result_to_jsonl(r);
        ctype = "application/x-ndjson";
    } else {
        out = xsql_script_result_to_json(r, include_sql);
        ctype = "application/json";
    }
    if (!out) {
        *out_err = "Out of memory";
        return false;
    }
    if (bound) {
        size_t len = strlen(out);
        if (len == 0 || out[len - 1] != '}') {
            xsqlc_free(out);
            *out_err = "Bound query formatter produced invalid JSON envelope";
            return false;
        }
        const char *suffix =
            ",\"request_protocol\":\"" XSQL_BOUND_QUERY_PROTOCOL "\"}";
        size_t slen = strlen(suffix);
        char *grown = (char *)xsqlc_malloc(len - 1 + slen + 1);
        if (!grown) {
            xsqlc_free(out);
            *out_err = "Out of memory";
            return false;
        }
        memcpy(grown, out, len - 1);
        memcpy(grown + len - 1, suffix, slen + 1);
        xsqlc_free(out);
        out = grown;
    }
    send_response(conn, 200, ctype, out, strlen(out));
    xsqlc_free(out);
    return true;
}

static void handle_query(xsql_http_server *s, struct mg_connection *conn,
                          const struct mg_request_info *ri) {
    struct request_cancel request_cancel;
    request_cancel.server = s;
    request_cancel.epoch = cancel_epoch_snapshot(s);

    size_t body_len = 0;
    bool body_oom = false;
    bool body_too_large = false;
    char *body = read_body(conn, ri, s->max_request_body_bytes, &body_len, &body_oom, &body_too_large);
    if (body_too_large) {
        send_json_err(conn, 413, "Request body too large");
        return;
    }
    if (body_oom) {
        send_json_err(conn, 500, "Out of memory");
        return;
    }
    if (!body || body_len == 0) {
        xsqlc_free(body);
        send_json_err(conn, 400, "Empty query");
        return;
    }

    bool gate_held = false;
    if (s->serialize_requests && !s->use_queue) {
        size_t max_q = s->max_queue_fn ? s->max_queue_fn(s->max_queue_fn_user)
                                       : s->max_queue;
        int timeout_ms = s->queue_admission_timeout_fn
                             ? s->queue_admission_timeout_fn(
                                   s->queue_admission_timeout_fn_user)
                             : s->queue_admission_timeout_ms;
        if (timeout_ms < 0) {
            timeout_ms = 0;
        }
        switch (gate_acquire(s, timeout_ms, max_q)) {
            case GATE_FULL:
                xsqlc_free(body);
                send_json(conn, 503,
                          "{\"success\":false,\"error\":\"Queue full\",\"hint\":"
                          "\"Reduce concurrency or increase max_queue\"}");
                return;
            case GATE_TIMEOUT:
                xsqlc_free(body);
                send_json(conn, 408,
                          "{\"success\":false,\"error\":\"Request timed out while "
                          "waiting for serialization\",\"hint\":\"Reduce "
                          "concurrency or increase queue_admission_timeout_ms\"}");
                return;
            case GATE_OK:
                gate_held = true;
                break;
        }
    }

    // Output format (default json); an unrecognized value is a 400. A value too
    // long for the buffer is unrecognized too, never a silent fallback to json.
    char fbuf[32];
    const char *format = "json";
    enum param_result fres = lookup_param(ri, "format", fbuf, sizeof(fbuf));
    if (fres == PARAM_TOO_LONG || (fres == PARAM_FOUND && fbuf[0])) {
        format = fbuf;
        if (fres == PARAM_TOO_LONG || !is_known_format(format)) {
            const char *msg;
            xsqlc_strbuf mb;
            xsqlc_sb_init(&mb);
            xsqlc_sb_append(&mb, "unrecognized ?format '");
            xsqlc_sb_append(&mb, fres == PARAM_TOO_LONG ? "<too long>" : format);
            xsqlc_sb_append(&mb,
                            "' (expected json, jsonl, text, csv, or tsv)");
            msg = xsqlc_sb_oom(&mb) ? NULL : xsqlc_sb_cstr(&mb);
            send_json_err(conn, 400, msg ? msg : "unrecognized ?format");
            xsqlc_sb_free(&mb);
            if (gate_held) {
                gate_release(s);
            }
            xsqlc_free(body);
            return;
        }
    }

    // Resolve SQL + JSON-body flags (+ optional bound-query protocol).
    const char *ctype_hdr = mg_get_header(conn, "Content-Type");
    bool declared_json = ctype_hdr && strstr(ctype_hdr, "application/json");
    char *sql = NULL;
    bool json_coe = false, json_incl = false;
    bool is_bound = false;
    xsql_param *bound_params = NULL;
    size_t bound_param_count = 0;
    char *expected_source = NULL;

    // Inspect JSON body first for bound-query protocol keys.
    {
        const char *trimmed = body;
        while (*trimmed == ' ' || *trimmed == '\t' || *trimmed == '\r' ||
               *trimmed == '\n') {
            ++trimmed;
        }
        if (declared_json || *trimmed == '{') {
            xsqlc_jval *jbody = xsqlc_json_parse(body);
            if (jbody && jbody->type == XSQLC_JOBJ) {
                const xsqlc_jval *jproto = xsqlc_json_member(jbody, "protocol");
                const xsqlc_jval *jparams = xsqlc_json_member(jbody, "params");
                const xsqlc_jval *jsrc =
                    xsqlc_json_member(jbody, "expected_source");
                if (jproto || jparams || jsrc) {
                    const xsqlc_jval *jsql = xsqlc_json_member(jbody, "sql");
                    if (!jsql || jsql->type != XSQLC_JSTR || !jproto ||
                        jproto->type != XSQLC_JSTR ||
                        strcmp(jproto->str ? jproto->str : "",
                               XSQL_BOUND_QUERY_PROTOCOL) != 0 ||
                        !jparams) {
                        xsqlc_json_free(jbody);
                        xsqlc_free(body);
                        send_json_coded_err(
                            conn, 400, "invalid_query_request",
                            "Require supported protocol, sql, and params");
                        if (gate_held) gate_release(s);
                        return;
                    }
                    for (size_t i = 0; i < jbody->nmembers; ++i) {
                        if (!is_allowed_bound_key(jbody->keys[i])) {
                            xsqlc_json_free(jbody);
                            xsqlc_free(body);
                            send_json_coded_err(
                                conn, 400, "invalid_query_request",
                                "Unknown bound-query request field");
                            if (gate_held) gate_release(s);
                            return;
                        }
                    }
                    if (!s->bound_parameters || !s->script_executor) {
                        xsqlc_json_free(jbody);
                        xsqlc_free(body);
                        send_json_coded_err(
                            conn, 422, "binding_not_supported",
                            "Executor does not support bound queries");
                        if (gate_held) gate_release(s);
                        return;
                    }
                    if (strcmp(format, "json") != 0 ||
                        mg_get_header(conn, "X-XSQL-Stream") != NULL) {
                        xsqlc_json_free(jbody);
                        xsqlc_free(body);
                        send_json_coded_err(
                            conn, 400, "invalid_query_request",
                            "Bound queries require buffered JSON");
                        if (gate_held) gate_release(s);
                        return;
                    }
                    if (jsrc) {
                        if (!s->expected_source) {
                            xsqlc_json_free(jbody);
                            xsqlc_free(body);
                            send_json_coded_err(
                                conn, 422, "context_not_supported",
                                "Executor does not support expected source context");
                            if (gate_held) gate_release(s);
                            return;
                        }
                        if (jsrc->type != XSQLC_JSTR || jsrc->strlen == 0 ||
                            !jsrc->str ||
                            memchr(jsrc->str, '\0', jsrc->strlen) != NULL) {
                            xsqlc_json_free(jbody);
                            xsqlc_free(body);
                            send_json_coded_err(
                                conn, 400, "invalid_query_request",
                                "Expected source must be a nonempty opaque string");
                            if (gate_held) gate_release(s);
                            return;
                        }
                        expected_source = xsqlc_strdup(jsrc->str);
                        if (!expected_source) {
                            xsqlc_json_free(jbody);
                            xsqlc_free(body);
                            send_json_err(conn, 500, "Out of memory");
                            if (gate_held) gate_release(s);
                            return;
                        }
                    }
                    char preflight_err[256];
                    preflight_err[0] = '\0';
                    char *checked_sql = NULL;
                    int prc = xsqlc_collect_safe_prepared_statement(
                        jsql->str ? jsql->str : "", jsql->strlen, &checked_sql,
                        NULL, NULL, preflight_err, sizeof(preflight_err));
                    if (prc != XSQL_OK) {
                        xsqlc_json_free(jbody);
                        xsqlc_free(body);
                        xsqlc_free(expected_source);
                        send_json_coded_err(conn, 400, "invalid_query_request",
                                            preflight_err[0]
                                                ? preflight_err
                                                : "Invalid bound SQL");
                        if (gate_held) gate_release(s);
                        return;
                    }
                    xsqlc_free(checked_sql);

                    char *perr = NULL;
                    int drc = xsqlc_decode_query_parameters_jval(
                        jparams, &bound_params, &bound_param_count, &perr);
                    if (drc != XSQL_OK) {
                        xsqlc_json_free(jbody);
                        xsqlc_free(body);
                        xsqlc_free(expected_source);
                        send_json_coded_err(
                            conn, 400, "invalid_query_request",
                            perr ? perr : "Invalid bound query parameters");
                        xsqlc_free(perr);
                        if (gate_held) gate_release(s);
                        return;
                    }
                    xsqlc_free(perr);
                    sql = xsqlc_strdup(jsql->str ? jsql->str : "");
                    if (!sql) {
                        xsqlc_json_free(jbody);
                        xsqlc_free(body);
                        xsqlc_free(expected_source);
                        xsql_free_query_parameters(bound_params,
                                                   bound_param_count);
                        send_json_err(conn, 500, "Out of memory");
                        if (gate_held) gate_release(s);
                        return;
                    }
                    json_coe = xsqlc_json_read_flag(jbody, "continue_on_error");
                    json_incl = xsqlc_json_read_flag(jbody, "include_sql");
                    is_bound = true;
                }
            }
            xsqlc_json_free(jbody);
        }
    }

    if (!is_bound) {
        xsqlc_qbody_status qb = xsqlc_resolve_query_body(
            body, declared_json, &sql, &json_coe, &json_incl);
        xsqlc_free(body);
        if (qb == XSQLC_QBODY_MALFORMED) {
            send_json_err(conn, 400, "malformed JSON request body");
            if (gate_held) {
                gate_release(s);
            }
            return;
        }
        if (qb == XSQLC_QBODY_MISSING_SQL) {
            send_json_err(conn, 400,
                          "JSON request body must be an object with a string \"sql\"");
            if (gate_held) {
                gate_release(s);
            }
            return;
        }
    } else {
        xsqlc_free(body);
    }

    if (!sql || sql[0] == '\0') {
        xsqlc_free(sql);
        xsql_free_query_parameters(bound_params, bound_param_count);
        xsqlc_free(expected_source);
        send_json_err(conn, 400, "Empty query");
        if (gate_held) {
            gate_release(s);
        }
        return;
    }

    // Options: query params ("1") OR JSON body flags; either enabling wins.
    xsql_script_opts opts;
    memset(&opts, 0, sizeof(opts));
    opts.struct_size = sizeof(opts);
    opts.should_cancel = request_should_cancel;
    opts.should_cancel_user = &request_cancel;
    char pbuf[8];
    if (get_param(ri, "continue_on_error", pbuf, sizeof(pbuf)) &&
        strcmp(pbuf, "1") == 0) {
        opts.continue_on_error = true;
    }
    if (get_param(ri, "include_sql", pbuf, sizeof(pbuf)) &&
        strcmp(pbuf, "1") == 0) {
        opts.include_sql = true;
    }
    if (json_coe) {
        opts.continue_on_error = true;
    }
    if (json_incl) {
        opts.include_sql = true;
    }
    if (is_bound) {
        if (opts.continue_on_error) {
            xsqlc_free(sql);
            xsql_free_query_parameters(bound_params, bound_param_count);
            xsqlc_free(expected_source);
            send_json_coded_err(
                conn, 400, "invalid_query_request",
                "continue_on_error is not supported for bound queries");
            if (gate_held) gate_release(s);
            return;
        }
        opts.has_parameters = true;
        opts.parameters = bound_params;
        opts.parameter_count = bound_param_count;
        opts.expected_source = expected_source;
    }
    apply_timeout_header(conn, &opts);

    // Real chunked streaming: only with a stream executor, only outside queue
    // mode, and only when the client opts in. Everyone else falls through to
    // the buffered dispatch below unchanged.
    bool stream_ndjson = false;
    if (!is_bound && s->stream_executor && !s->use_queue &&
        stream_requested(conn, &stream_ndjson)) {
        // The stream only knows two shapes: the JSON envelope, and NDJSON
        // (which is what ?format=jsonl asks for). Taking the stream anyway
        // would hand csv/tsv/text (or jsonl under a non-ndjson header) a JSON
        // body with no sign its format was ignored, so reject it before the
        // executor runs, like any unrecognized ?format.
        const bool format_matches_stream =
            strcmp(format, "json") == 0 ||
            (strcmp(format, "jsonl") == 0 && stream_ndjson);
        if (!format_matches_stream) {
            const char *hdr = mg_get_header(conn, "X-XSQL-Stream");
            xsqlc_strbuf mb;
            xsqlc_sb_init(&mb);
            xsqlc_sb_append(&mb, "?format=");
            xsqlc_sb_append(&mb, format);
            xsqlc_sb_append(&mb, " is incompatible with X-XSQL-Stream: ");
            xsqlc_sb_append(&mb, hdr ? hdr : "");
            xsqlc_sb_append(&mb,
                            " (streaming only supports json, or jsonl with "
                            "X-XSQL-Stream: ndjson -- drop ?format= or "
                            "X-XSQL-Stream to use the other)");
            send_json_err(conn, 400,
                          xsqlc_sb_oom(&mb)
                              ? "?format= is incompatible with X-XSQL-Stream"
                              : xsqlc_sb_cstr(&mb));
            xsqlc_sb_free(&mb);
            xsqlc_free(sql);
            xsql_free_query_parameters(bound_params, bound_param_count);
            xsqlc_free(expected_source);
            if (gate_held) {
                gate_release(s);
            }
            return;
        }
        // Re-arm the /cancel snapshot at execution start, so a cancel that
        // arrived while this request waited at the serialize gate is not
        // collateral.
        request_cancel.epoch = cancel_epoch_snapshot(s);
        stream_query(s, conn, sql, &opts, stream_ndjson);
        xsqlc_free(sql);
        xsql_free_query_parameters(bound_params, bound_param_count);
        xsqlc_free(expected_source);
        if (gate_held) {
            gate_release(s);
        }
        return;
    }

    // Executor precedence: script > statement > query_fn.
    if (s->script_executor) {
        xsql_http_buffered_response buf_res;
        memset(&buf_res, 0, sizeof(buf_res));
        buf_res.status = 200;
        xsql_http_buffered_recovery_fn recover_fn = NULL;
        xsql_http_buffered_recovery_cleanup_fn recover_cleanup = NULL;
        void *recover_user = NULL;
        if (s->prepare_buffered_response_recovery) {
            s->prepare_buffered_response_recovery(
                sql, &opts, format, &buf_res, &recover_fn, &recover_cleanup,
                &recover_user, s->prepare_buffered_response_recovery_user);
        }

        xsql_script_result *r = NULL;
        request_cancel.epoch = cancel_epoch_snapshot(s);  // execution starts now
        int rc = s->script_executor(sql, &opts, &r, s->script_executor_user);
        const char *fail_msg = NULL;
        bool ok = false;
        if (rc != XSQL_OK || !r) {
            fail_msg = "thinclient script executor returned an error";
        } else {
            ok = send_formatted_bound_or_plain(conn, r, format,
                                               opts.include_sql, is_bound,
                                               &fail_msg);
        }
        if (!ok) {
            bool recovered = false;
            if (recover_fn) {
                recovered = recover_fn(r, fail_msg ? fail_msg : "error",
                                       &buf_res, recover_user);
            }
            if (recovered) {
                send_buffered_response(conn, &buf_res);
            } else {
                send_json_err(conn, 500,
                              fail_msg ? fail_msg : "Internal server error");
            }
        }
        xsql_script_result_free(r);
        if (recover_cleanup) {
            recover_cleanup(recover_user);
        }
        buffered_response_free(&buf_res);
    } else if (s->statement_executor) {
        xsql_http_buffered_response buf_res;
        memset(&buf_res, 0, sizeof(buf_res));
        buf_res.status = 200;
        xsql_http_buffered_recovery_fn recover_fn = NULL;
        xsql_http_buffered_recovery_cleanup_fn recover_cleanup = NULL;
        void *recover_user = NULL;
        if (s->prepare_buffered_response_recovery) {
            s->prepare_buffered_response_recovery(
                sql, &opts, format, &buf_res, &recover_fn, &recover_cleanup,
                &recover_user, s->prepare_buffered_response_recovery_user);
        }

        xsql_script_result *r = NULL;
        enum admit_result admission = ADMIT_OK;
        if (s->use_queue) {
            r = queue_and_wait_script(s, sql, &opts, &admission);
        } else {
            request_cancel.epoch = cancel_epoch_snapshot(s);
            xsql_run_script(sql, s->statement_executor,
                            s->statement_executor_user, &opts, &r);
        }
        const char *fail_msg = NULL;
        bool ok = false;
        if (!r) {
            fail_msg = "Out of memory";
        } else if (admission == ADMIT_OK) {
            ok = send_formatted_bound_or_plain(conn, r, format,
                                               opts.include_sql, false,
                                               &fail_msg);
        } else {
            char *json = xsql_script_result_to_json(r, opts.include_sql);
            if (json) {
                send_json(conn, admission_http_status(admission), json);
                xsqlc_free(json);
                ok = true;
            } else {
                fail_msg = "Out of memory";
            }
        }
        if (!ok) {
            bool recovered = false;
            if (recover_fn) {
                recovered = recover_fn(r, fail_msg ? fail_msg : "error",
                                       &buf_res, recover_user);
            }
            if (recovered) {
                send_buffered_response(conn, &buf_res);
            } else {
                send_json_err(conn, 500,
                              fail_msg ? fail_msg : "Internal server error");
            }
        }
        xsql_script_result_free(r);
        if (recover_cleanup) {
            recover_cleanup(recover_user);
        }
        buffered_response_free(&buf_res);
    } else if (s->query_fn) {
        enum admit_result admission = ADMIT_OK;
        char *result = s->use_queue
            ? queue_and_wait(s, sql, &admission)
            : invoke_query_fn(s, sql);
        if (!result) {
            send_json_err(conn, 500, "Out of memory");
        } else if (strcmp(format, "json") == 0) {
            send_json(conn, admission_http_status(admission), result);
            xsqlc_free(result);
        } else {
            if (admission != ADMIT_OK) {
                send_json(conn, admission_http_status(admission), result);
                xsqlc_free(result);
                xsqlc_free(sql);
                if (gate_held) {
                    gate_release(s);
                }
                return;
            }
            xsql_script_result *r = NULL;
            xsql_script_result_from_json(result, &r);
            xsqlc_free(result);
            if (r) {
                send_formatted(conn, r, format, false);
                xsql_script_result_free(r);
            } else {
                send_json_err(conn, 500, "Out of memory");
            }
        }
    } else {
        send_json_err(conn, 500, "Query callback not set");
    }

    xsqlc_free(sql);
    xsql_free_query_parameters(bound_params, bound_param_count);
    xsqlc_free(expected_source);
    if (gate_held) {
        gate_release(s);
    }
}

static void handle_cancel(xsql_http_server *s, struct mg_connection *conn) {
    // Only the whole-script executor receives ScriptOptions and can propagate
    // cancellation into an in-flight statement. The statement and legacy
    // callbacks can at most notice it between calls, so do not claim support.
    if (!s->script_executor) {
        send_json(
            conn, 409,
            "{\"success\":false,\"error\":\"cancellation is not supported by "
            "the configured executor\"}");
        return;
    }
    xsqlc_mtx_lock(s->cancel_mtx);
    ++s->cancel_epoch;
    xsqlc_mtx_unlock(s->cancel_mtx);
    // Forward to the downstream hook only after the local epoch moved, so the
    // local query stops whether or not propagation succeeds. A failure is a 502:
    // answering 200 would tell the client the whole chain was cancelled when
    // only the local epoch moved.
    if (s->cancel_fn) {
        char err[512];
        err[0] = '\0';
        if (s->cancel_fn(err, sizeof(err), s->cancel_user) != 0) {
            err[sizeof(err) - 1] = '\0';
            xsqlc_strbuf mb;
            xsqlc_sb_init(&mb);
            xsqlc_sb_append(&mb,
                            "local cancellation requested, but downstream "
                            "propagation failed");
            if (err[0]) {
                xsqlc_sb_append(&mb, ": ");
                xsqlc_sb_append(&mb, err);
            }
            send_json_err(conn, 502,
                          xsqlc_sb_oom(&mb)
                              ? "local cancellation requested, but downstream "
                                "propagation failed"
                              : xsqlc_sb_cstr(&mb));
            xsqlc_sb_free(&mb);
            return;
        }
    }
    send_json(conn, 200,
              "{\"success\":true,\"message\":\"cancel requested\"}");
}

static void shutdown_worker(void *arg) {
    xsql_http_server *s = (xsql_http_server *)arg;
    sleep_ms(100);
    xsql_http_server_stop(s);
    xsqlc_mtx_lock(s->latch_mtx);
    if (s->shutdown_inflight > 0) {
        --s->shutdown_inflight;
    }
    xsqlc_cond_broadcast(s->latch_cv);
    xsqlc_mtx_unlock(s->latch_mtx);
}

static void handle_shutdown(xsql_http_server *s, struct mg_connection *conn) {
    send_json(conn, 200, "{\"success\":true,\"message\":\"Shutting down\"}");
    xsqlc_mtx_lock(s->latch_mtx);
    ++s->shutdown_inflight;
    xsqlc_mtx_unlock(s->latch_mtx);
    if (xsqlc_thread_spawn_detached(shutdown_worker, s) != XSQL_OK) {
        // The worker that owed the decrement never started; undo it so free()'s
        // latch wait cannot hang.
        xsqlc_mtx_lock(s->latch_mtx);
        if (s->shutdown_inflight > 0) {
            --s->shutdown_inflight;
        }
        xsqlc_cond_broadcast(s->latch_cv);
        xsqlc_mtx_unlock(s->latch_mtx);
    }
}

static const xsql_http_route *match_route(xsql_http_server *s, const char *method,
                                          const char *path) {
    for (size_t i = 0; i < s->nroutes; ++i) {
        const xsql_http_route *r = &s->routes[i];
        if (r->method && r->path && strcmp(r->method, method) == 0 &&
            strcmp(r->path, path) == 0) {
            return r;
        }
    }
    return NULL;
}

static int dispatch_inner(struct mg_connection *conn, xsql_http_server *s) {
    const struct mg_request_info *ri = mg_get_request_info(conn);
    const char *method = ri->request_method ? ri->request_method : "";
    const char *path = ri->local_uri ? ri->local_uri : ri->request_uri;
    if (!path) {
        path = "";
    }

    if (strcmp(path, "/") == 0 && strcmp(method, "GET") == 0) {
        handle_root(s, conn);
        return 1;
    }
    if (strcmp(path, "/help") == 0 && strcmp(method, "GET") == 0) {
        send_response(conn, 200, "text/plain", s->help_text ? s->help_text : "",
                      s->help_text ? strlen(s->help_text) : 0);
        return 1;
    }
    if (strcmp(path, "/query") == 0 && strcmp(method, "POST") == 0) {
        if (check_auth(s, conn)) {
            handle_query(s, conn, ri);
        }
        return 1;
    }
    if (strcmp(path, "/status") == 0 && strcmp(method, "GET") == 0) {
        if (!s->status_requires_auth || check_auth(s, conn)) {
            handle_status(s, conn);
        }
        return 1;
    }
    if (strcmp(path, "/cancel") == 0 && strcmp(method, "POST") == 0) {
        if (check_auth(s, conn)) {
            handle_cancel(s, conn);
        }
        return 1;
    }
    if (strcmp(path, "/shutdown") == 0 && strcmp(method, "POST") == 0) {
        if (check_auth(s, conn)) {
            handle_shutdown(s, conn);
        }
        return 1;
    }

    const xsql_http_route *route = match_route(s, method, path);
    if (route && route->handler) {
        if (!check_auth(s, conn)) {
            return 1;
        }
        size_t body_len = 0;
        bool body_oom = false;
        bool body_too_large = false;
        char *body = read_body(conn, ri, s->max_request_body_bytes, &body_len, &body_oom, &body_too_large);
        if (body_too_large) {
            send_json_err(conn, 413, "Request body too large");
            return 1;
        }
        if (body_oom) {
            send_json_err(conn, 500, "Out of memory");
            return 1;
        }
        xsql_http_response resp;
        memset(&resp, 0, sizeof(resp));
        resp.status = 200;
        route->handler(body ? body : "", &resp, route->user);
        const char *ctype = resp.content_type ? resp.content_type
                            : (route->content_type ? route->content_type
                                                   : "text/plain");
        send_response(conn, resp.status, ctype, resp.body ? resp.body : "",
                      resp.body_len);
        response_reset(&resp);
        xsqlc_free(body);
        return 1;
    }

    send_json_err(conn, 404, "Not found");
    return 1;
}

// civetweb request entry point. Brackets dispatch_inner with the in-flight
// counter so stop() can wait for every handler (including a queued one just
// woken by drain) to finish writing before mg_stop() closes its socket.
static int dispatch(struct mg_connection *conn, void *cbdata) {
    xsql_http_server *s = (xsql_http_server *)cbdata;
    xsqlc_mtx_lock(s->inflight_mtx);
    ++s->inflight;
    xsqlc_mtx_unlock(s->inflight_mtx);

    int rc = dispatch_inner(conn, s);

    xsqlc_mtx_lock(s->inflight_mtx);
    --s->inflight;
    xsqlc_cond_broadcast(s->inflight_cv);
    xsqlc_mtx_unlock(s->inflight_mtx);
    return rc;
}

// ===========================================================================
// Lifecycle
// ===========================================================================

static void free_routes(xsql_http_server *s) {
    for (size_t i = 0; i < s->nroutes; ++i) {
        xsqlc_free((char *)s->routes[i].method);
        xsqlc_free((char *)s->routes[i].path);
        xsqlc_free((char *)s->routes[i].content_type);
    }
    xsqlc_free(s->routes);
    s->routes = NULL;
    s->nroutes = 0;
}

static void free_status_fields(xsql_http_server *s) {
    for (size_t i = 0; i < s->nstatus_fields; ++i) {
        xsqlc_free((char *)s->status_fields[i].key);
        xsqlc_free((char *)s->status_fields[i].value);
    }
    xsqlc_free(s->status_fields);
    s->status_fields = NULL;
    s->nstatus_fields = 0;
}

static void server_destroy(xsql_http_server *s) {
    free_routes(s);
    free_status_fields(s);
    xsqlc_free(s->tool_name);
    xsqlc_free(s->help_text);
    xsqlc_free(s->bind_address);
    xsqlc_free(s->auth_token);
    xsqlc_mtx_destroy(s->state_mtx);
    xsqlc_mtx_destroy(s->lifecycle_mtx);
    xsqlc_mtx_destroy(s->queue_mtx);
    xsqlc_cond_destroy(s->queue_cv);
    xsqlc_mtx_destroy(s->ser_mtx);
    xsqlc_cond_destroy(s->ser_cv);
    xsqlc_mtx_destroy(s->latch_mtx);
    xsqlc_cond_destroy(s->latch_cv);
    xsqlc_mtx_destroy(s->inflight_mtx);
    xsqlc_cond_destroy(s->inflight_cv);
    xsqlc_mtx_destroy(s->cancel_mtx);
    xsqlc_free(s);
}

// Copy a borrowed config string; returns false only on OOM (with *slot left NULL).
static bool copy_opt(char **slot, const char *s) {
    if (!s) {
        *slot = NULL;
        return true;
    }
    *slot = xsqlc_strdup(s);
    return *slot != NULL;
}

int xsql_http_server_new(const xsql_http_server_config *cfg,
                         xsql_http_server **out) {
    if (out) {
        *out = NULL;
    }
    if (!cfg || !out) {
        return XSQL_MISUSE;
    }
    // A whole-script executor has no main-thread queue path.
    if (cfg->script_executor && cfg->use_queue) {
        return XSQL_MISUSE;
    }

    xsql_http_server *s = (xsql_http_server *)xsqlc_malloc(sizeof(*s));
    if (!s) {
        return XSQL_NO_MEMORY;
    }
    memset(s, 0, sizeof(*s));

    s->port_config = cfg->port;
    s->allow_insecure_no_auth = cfg->allow_insecure_no_auth;
    s->script_executor = cfg->script_executor;
    s->script_executor_user = cfg->script_executor_user;
    s->statement_executor = cfg->statement_executor;
    s->statement_executor_user = cfg->statement_executor_user;
    s->query_fn = cfg->query_fn;
    s->query_fn_user = cfg->query_fn_user;
    s->status_fn = cfg->status_fn;
    s->status_fn_user = cfg->status_fn_user;
    s->queue_admission_timeout_ms =
        cfg->queue_admission_timeout_ms != 0 ? cfg->queue_admission_timeout_ms
                                             : 60000;
    s->max_queue = cfg->max_queue;
    s->queue_admission_timeout_fn = cfg->queue_admission_timeout_fn;
    s->queue_admission_timeout_fn_user = cfg->queue_admission_timeout_fn_user;
    s->max_queue_fn = cfg->max_queue_fn;
    s->max_queue_fn_user = cfg->max_queue_fn_user;
    s->use_queue = cfg->use_queue;
    s->serialize_requests = cfg->serialize_requests;
    s->status_requires_auth =
        XSQLC_CFG_HAS(cfg, status_requires_auth)
            ? cfg->status_requires_auth != XSQL_HTTP_STATUS_AUTH_PUBLIC
            : true;
    s->max_request_body_bytes =
        XSQLC_CFG_HAS(cfg, max_request_body_bytes) ? cfg->max_request_body_bytes
                                                   : 0;
    if (XSQLC_CFG_HAS(cfg, cancel_user)) {
        s->cancel_fn = cfg->cancel_fn;
        s->cancel_user = cfg->cancel_user;
    }
    if (XSQLC_CFG_HAS(cfg, stream_user)) {
        s->stream_executor = cfg->stream_executor;
        s->stream_user = cfg->stream_user;
    }
    if (XSQLC_CFG_HAS(cfg, bound_parameters)) {
        s->bound_parameters = cfg->bound_parameters;
    }
    if (XSQLC_CFG_HAS(cfg, expected_source)) {
        s->expected_source = cfg->expected_source;
    }
    if (XSQLC_CFG_HAS(cfg, prepare_buffered_response_recovery_user)) {
        s->prepare_buffered_response_recovery =
            cfg->prepare_buffered_response_recovery;
        s->prepare_buffered_response_recovery_user =
            cfg->prepare_buffered_response_recovery_user;
    }
    s->interrupt_fn = NULL;

    bool ok = copy_opt(&s->tool_name, cfg->tool_name ? cfg->tool_name : "xsql") &&
              copy_opt(&s->help_text, cfg->help_text ? cfg->help_text : "") &&
              copy_opt(&s->bind_address,
                       cfg->bind_address ? cfg->bind_address : "127.0.0.1");
    if (ok && cfg->auth_token && cfg->auth_token[0]) {
        ok = copy_opt(&s->auth_token, cfg->auth_token);
    }

    if (ok && cfg->status_fields && cfg->status_fields_count > 0) {
        size_t bytes = 0;
        if (!xsqlc_mul_ok(
                cfg->status_fields_count, sizeof(*s->status_fields),
                &bytes)) {
            ok = false;
        } else {
            s->status_fields =
                (xsql_http_status_field *)xsqlc_malloc(bytes);
        }
        if (!s->status_fields) {
            ok = false;
        } else {
            memset(s->status_fields, 0,
                   cfg->status_fields_count * sizeof(*s->status_fields));
            s->nstatus_fields = cfg->status_fields_count;
            for (size_t i = 0; ok && i < cfg->status_fields_count; ++i) {
                const xsql_http_status_field *src = &cfg->status_fields[i];
                char *k = NULL, *v = NULL;
                ok = copy_opt(&k, src->key) && copy_opt(&v, src->value);
                s->status_fields[i].key = k;
                s->status_fields[i].value = v;
            }
        }
    }

    if (ok && cfg->extra_routes && cfg->extra_routes_count > 0) {
        size_t bytes = 0;
        if (!xsqlc_mul_ok(
                cfg->extra_routes_count, sizeof(*s->routes), &bytes)) {
            ok = false;
        } else {
            s->routes = (xsql_http_route *)xsqlc_malloc(bytes);
        }
        if (!s->routes) {
            ok = false;
        } else {
            memset(s->routes, 0, cfg->extra_routes_count * sizeof(*s->routes));
            s->nroutes = cfg->extra_routes_count;
            for (size_t i = 0; ok && i < cfg->extra_routes_count; ++i) {
                const xsql_http_route *src = &cfg->extra_routes[i];
                char *m = NULL, *p = NULL, *ct = NULL;
                ok = copy_opt(&m, src->method) && copy_opt(&p, src->path) &&
                     copy_opt(&ct, src->content_type);
                s->routes[i].method = m;
                s->routes[i].path = p;
                s->routes[i].content_type = ct;
                s->routes[i].handler = src->handler;
                s->routes[i].user = src->user;
            }
        }
    }

    if (ok) {
        ok = xsqlc_mtx_init(&s->state_mtx) == XSQL_OK &&
             xsqlc_mtx_init(&s->lifecycle_mtx) == XSQL_OK &&
             xsqlc_mtx_init(&s->queue_mtx) == XSQL_OK &&
             xsqlc_cond_init(&s->queue_cv) == XSQL_OK &&
             xsqlc_mtx_init(&s->ser_mtx) == XSQL_OK &&
             xsqlc_cond_init(&s->ser_cv) == XSQL_OK &&
             xsqlc_mtx_init(&s->latch_mtx) == XSQL_OK &&
             xsqlc_cond_init(&s->latch_cv) == XSQL_OK &&
              xsqlc_mtx_init(&s->inflight_mtx) == XSQL_OK &&
              xsqlc_cond_init(&s->inflight_cv) == XSQL_OK &&
              xsqlc_mtx_init(&s->cancel_mtx) == XSQL_OK;
    }

    if (!ok) {
        server_destroy(s);
        return XSQL_NO_MEMORY;
    }

    *out = s;
    return XSQL_OK;
}

int xsql_http_server_start(xsql_http_server *s) {
    if (!s) {
        return -1;
    }
    xsqlc_mtx_lock(s->lifecycle_mtx);
    xsqlc_mtx_lock(s->state_mtx);
    if (s->running) {
        int p = s->port;
        xsqlc_mtx_unlock(s->state_mtx);
        xsqlc_mtx_unlock(s->lifecycle_mtx);
        return p;
    }
    xsqlc_mtx_unlock(s->state_mtx);

    // Refuse a non-loopback bind without a token unless explicitly allowed.
    if (!is_loopback(s->bind_address) &&
        (!s->auth_token || s->auth_token[0] == '\0') &&
        !s->allow_insecure_no_auth) {
        xsqlc_mtx_unlock(s->lifecycle_mtx);
        return -1;
    }

    // Candidate ports: a single configured port, or a random scan of [8100,8999]
    // (a wide 900-slot band clear of the tools' fixed defaults, matching libxsql).
    int candidates[901];
    int ncand;
    if (s->port_config != 0) {
        candidates[0] = s->port_config;
        ncand = 1;
    } else {
        unsigned base =
            (unsigned)((mono_now_ms() ^ (long long)(size_t)s) & 0x7fffffff);
        for (int off = 0; off < 900; ++off) {
            candidates[off] = 8100 + (int)((base + (unsigned)off) % 900u);
        }
        // If the preferred band is exhausted, ask the kernel for any available
        // ephemeral port. CivetWeb performs the actual bind, so this has no
        // probe-then-bind race.
        candidates[900] = 0;
        ncand = 901;
    }

    // civetweb's listening spec takes an IPv6 address bracketed ("[::1]:8100",
    // "[::]:8100"); xsql_format_url_host brackets one and maps an empty bind to
    // 127.0.0.1, the same rendering url() reports.
    char *spec_host = xsql_format_url_host(s->bind_address);
    if (!spec_host) {
        xsqlc_mtx_unlock(s->lifecycle_mtx);
        return -1;
    }
    for (int i = 0; i < ncand; ++i) {
        char ports[128];
        int need = snprintf(ports, sizeof(ports), "%s:%d", spec_host,
                            candidates[i]);
        if (need < 0 || (size_t)need >= sizeof(ports)) {
            // A caller-supplied bind_address too long for the buffer would be
            // silently truncated and bind to a wrong/garbage listening spec —
            // fail the bind instead. (Address is loop-invariant, so this fails
            // once for every candidate; -1 aborts start cleanly.)
            xsqlc_free(spec_host);
            xsqlc_mtx_unlock(s->lifecycle_mtx);
            return -1;
        }
        // Keep-alive (C++ 736d023 raised httplib's 5-request ceiling for batch
        // clients issuing many small queries). civetweb has no per-connection
        // request cap at all, so a connection serves requests until the client
        // closes it, sends Connection: close, idles past keep_alive_timeout_ms
        // (civetweb's 500 ms default), or leaves a request body unread (the 413
        // path), which makes civetweb close. Every response here is framed by
        // Content-Length or chunked encoding, which keep-alive requires. An idle
        // kept-alive connection does not delay stop(): mg_stop() returns within
        // one SOCKET_TIMEOUT_QUANTUM (200 ms), unlike httplib, whose stop waits
        // out the idle timeout (the reason C++ bounded the count, not the idle
        // time).
        const char *opts[] = {"listening_ports", ports, "num_threads", "32",
                              "enable_keep_alive", "yes", NULL};
        struct mg_context *ctx = mg_start(NULL, NULL, opts);
        if (!ctx) {
            continue;
        }
        int bound_port = candidates[i];
        if (bound_port == 0) {
            struct mg_server_port server_port;
            memset(&server_port, 0, sizeof(server_port));
            if (mg_get_server_ports(ctx, 1, &server_port) != 1 ||
                server_port.port <= 0) {
                mg_stop(ctx);
                continue;
            }
            bound_port = server_port.port;
        }
        // Admit queries before any route can answer: until the handler is set
        // civetweb answers 404, so a client that sees GET /status succeed never
        // has its next /query refused with "Server not running".
        xsqlc_mtx_lock(s->state_mtx);
        s->ctx = ctx;
        s->port = bound_port;
        s->running = true;
        xsqlc_mtx_unlock(s->state_mtx);
        mg_set_request_handler(ctx, "/", dispatch, s);
        xsqlc_free(spec_host);
        xsqlc_mtx_unlock(s->lifecycle_mtx);
        return bound_port;
    }
    xsqlc_free(spec_host);
    xsqlc_mtx_unlock(s->lifecycle_mtx);
    return -1;
}

void xsql_http_server_stop(xsql_http_server *s) {
    if (!s) {
        return;
    }
    xsqlc_mtx_lock(s->lifecycle_mtx);
    xsqlc_mtx_lock(s->state_mtx);
    s->running = false;
    struct mg_context *ctx = s->ctx;
    s->ctx = NULL;
    s->port = 0;
    xsqlc_mtx_unlock(s->state_mtx);

    xsqlc_cond_broadcast(s->queue_cv);          // wake any owner-thread waiter
    drain_pending(s, "HTTP server stopped");    // fail queued commands

    // Let in-flight handlers finish flushing before civetweb tears their sockets
    // down, so a drained queued request delivers its shutdown envelope instead of
    // a bare connection drop. Bounded: a wedged user callback must not hang here
    // (mg_stop would block on that worker's join anyway).
    long long deadline = mono_now_ms() + 5000;
    xsqlc_mtx_lock(s->inflight_mtx);
    while (s->inflight > 0) {
        long long rem = deadline - mono_now_ms();
        if (rem <= 0) {
            break;
        }
        xsqlc_cond_wait_for(s->inflight_cv, s->inflight_mtx, (int)rem);
    }
    xsqlc_mtx_unlock(s->inflight_mtx);

    if (ctx) {
        mg_stop(ctx);  // blocks until civetweb workers drain
    }
    xsqlc_mtx_unlock(s->lifecycle_mtx);
}

void xsql_http_server_free(xsql_http_server *s) {
    if (!s) {
        return;
    }
    xsql_http_server_stop(s);
    // Wait (unbounded, deliberately) for any detached /shutdown thread to finish
    // touching our members before we free them — a diagnosable hang over a UAF.
    xsqlc_mtx_lock(s->latch_mtx);
    while (s->shutdown_inflight > 0) {
        xsqlc_cond_wait_for(s->latch_cv, s->latch_mtx, 0);
    }
    xsqlc_mtx_unlock(s->latch_mtx);
    server_destroy(s);
}

bool xsql_http_server_is_running(const xsql_http_server *s) {
    if (!s) {
        return false;
    }
    xsql_http_server *m = (xsql_http_server *)s;
    return server_running(m);
}

int xsql_http_server_port(const xsql_http_server *s) {
    if (!s) {
        return 0;
    }
    xsql_http_server *m = (xsql_http_server *)s;
    xsqlc_mtx_lock(m->state_mtx);
    int p = m->port;
    xsqlc_mtx_unlock(m->state_mtx);
    return p;
}

char *xsql_http_server_url(const xsql_http_server *s) {
    if (!s) {
        return NULL;
    }
    xsql_http_server *m = (xsql_http_server *)s;
    xsqlc_mtx_lock(m->state_mtx);
    int port = m->port;
    xsqlc_mtx_unlock(m->state_mtx);
    char *host = xsql_format_url_host(m->bind_address);  // "::1" => "[::1]"
    if (!host) {
        return NULL;
    }
    xsqlc_strbuf sb;
    xsqlc_sb_init(&sb);
    xsqlc_sb_append(&sb, "http://");
    xsqlc_sb_append(&sb, host);
    xsqlc_free(host);
    xsqlc_sb_putc(&sb, ':');
    xsqlc_sb_append_i64(&sb, port);
    if (xsqlc_sb_oom(&sb)) {
        xsqlc_sb_free(&sb);
        return NULL;
    }
    return xsqlc_sb_detach(&sb);
}

void xsql_http_server_run_until_stopped(xsql_http_server *s) {
    if (!s) {
        return;
    }
    while (server_running(s)) {
        if (s->interrupt_fn && s->interrupt_fn(s->interrupt_user)) {
            xsql_http_server_stop(s);
            break;
        }
        process_one_internal(s, 100);
    }
}

bool xsql_http_server_process_one_command(xsql_http_server *s) {
    if (!s) {
        return false;
    }
    return process_one_internal(s, 0);
}

void xsql_http_server_set_interrupt_check(xsql_http_server *s,
                                          xsql_http_interrupt_fn fn, void *user) {
    if (!s) {
        return;
    }
    s->interrupt_fn = fn;
    s->interrupt_user = user;
}
