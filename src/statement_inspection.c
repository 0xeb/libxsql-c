// Copyright (c) 2024-2026 Elias Bachaalany
// SPDX-License-Identifier: LicenseRef-Human-Origin-Source-1.0
//
// This file is licensed under the Human-Origin Source License v1.0.
// See LICENSE.

// statement_inspection.c — prepare-only SQL statement inspection over SQLite's
// authorizer without stepping any row or disturbing db->last_error.

#include <libxsqlc/statement_inspection.h>

#include "internal/internal.h"
#include "internal/statement_sql.h"
#include "internal/vtab_core.h"

#include <sqlite3.h>

#include <limits.h>
#include <stdio.h>
#include <string.h>

typedef struct owned_access {
    xsql_statement_access pub;
    char *schema;
    char *object;
    char *column;
    char *argument;
    char *origin;
} owned_access;

struct xsql_statement_inspection {
    bool          complete;
    bool          readonly;
    char         *error;
    owned_access *accesses;
    size_t        access_count;
    size_t        access_cap;
};

typedef enum insp_failure {
    INSP_FAIL_NONE = 0,
    INSP_FAIL_LIMIT,
    INSP_FAIL_DENIED,
    INSP_FAIL_UNKNOWN,
    INSP_FAIL_OOM
} insp_failure;

struct xsqlc_inspection_capture {
    xsql_statement_inspection          *result;
    size_t                              max_events;
    size_t                              max_text_bytes;
    size_t                              text_bytes;
    const xsql_statement_access_policy *policy;
    insp_failure                        failure;
};

static bool is_schema_action(int action) {
    switch (action) {
        case SQLITE_CREATE_INDEX:
        case SQLITE_CREATE_TABLE:
        case SQLITE_CREATE_TEMP_INDEX:
        case SQLITE_CREATE_TEMP_TABLE:
        case SQLITE_CREATE_TEMP_TRIGGER:
        case SQLITE_CREATE_TEMP_VIEW:
        case SQLITE_CREATE_TRIGGER:
        case SQLITE_CREATE_VIEW:
        case SQLITE_CREATE_VTABLE:
        case SQLITE_DROP_INDEX:
        case SQLITE_DROP_TABLE:
        case SQLITE_DROP_TEMP_INDEX:
        case SQLITE_DROP_TEMP_TABLE:
        case SQLITE_DROP_TEMP_TRIGGER:
        case SQLITE_DROP_TEMP_VIEW:
        case SQLITE_DROP_TRIGGER:
        case SQLITE_DROP_VIEW:
        case SQLITE_DROP_VTABLE:
        case SQLITE_REINDEX:
        case SQLITE_ANALYZE:
            return true;
        default:
            return false;
    }
}

static bool is_control_action(int action) {
    switch (action) {
        case SQLITE_TRANSACTION:
        case SQLITE_SAVEPOINT:
        case SQLITE_ATTACH:
        case SQLITE_DETACH:
        case SQLITE_PRAGMA:
        case SQLITE_COPY:
            return true;
        default:
            return false;
    }
}

static bool policy_allows(const xsql_statement_access_policy *policy,
                          const xsql_statement_access *acc) {
    if (!policy) {
        return acc->kind != XSQL_ACCESS_UNKNOWN;
    }
    if (acc->kind == XSQL_ACCESS_FUNCTION) {
        for (size_t i = 0; i < policy->function_count; ++i) {
            if (policy->functions && policy->functions[i] &&
                sqlite3_stricmp(policy->functions[i], acc->object) == 0) {
                return true;
            }
        }
        return false;
    }
    if (!policy->tables) {
        return false;
    }
    const char *acc_schema =
        (acc->schema && acc->schema[0]) ? acc->schema : "main";
    for (size_t i = 0; i < policy->table_count; ++i) {
        const xsql_statement_table_permission *tp = &policy->tables[i];
        const char *tp_schema =
            (tp->schema && tp->schema[0]) ? tp->schema : "main";
        if (!tp->table || sqlite3_stricmp(tp_schema, acc_schema) != 0 ||
            sqlite3_stricmp(tp->table, acc->object) != 0) {
            continue;
        }
        switch (acc->kind) {
            case XSQL_ACCESS_READ:   if (tp->allow_read) return true; break;
            case XSQL_ACCESS_INSERT: if (tp->allow_insert) return true; break;
            case XSQL_ACCESS_UPDATE: if (tp->allow_update) return true; break;
            case XSQL_ACCESS_DELETE: if (tp->allow_delete) return true; break;
            default: break;
        }
    }
    return false;
}

int xsqlc_inspection_authorize(struct xsqlc_inspection_capture *cap, int action,
                               const char *a1, const char *a2,
                               const char *db_name, const char *trigger) {
    if (!cap) {
        return SQLITE_OK;
    }
    if (cap->failure != INSP_FAIL_NONE) {
        return SQLITE_DENY;
    }
    if (action == SQLITE_SELECT || action == SQLITE_RECURSIVE) {
        return SQLITE_OK;
    }

    xsql_statement_access_kind kind = XSQL_ACCESS_UNKNOWN;
    const char *schema = db_name;
    const char *obj = a1;
    const char *col = NULL;
    const char *arg = NULL;

    switch (action) {
        case SQLITE_READ:
            kind = XSQL_ACCESS_READ;
            col = a2;
            break;
        case SQLITE_INSERT:
            kind = XSQL_ACCESS_INSERT;
            break;
        case SQLITE_UPDATE:
            kind = XSQL_ACCESS_UPDATE;
            col = a2;
            break;
        case SQLITE_DELETE:
            kind = XSQL_ACCESS_DELETE;
            break;
        case SQLITE_FUNCTION:
            kind = XSQL_ACCESS_FUNCTION;
            obj = a2;
            break;
        case SQLITE_ALTER_TABLE:
            kind = XSQL_ACCESS_SCHEMA;
            schema = a1;
            obj = a2;
            break;
        default:
            if (is_schema_action(action)) {
                kind = XSQL_ACCESS_SCHEMA;
                arg = a2;
            } else if (is_control_action(action)) {
                kind = XSQL_ACCESS_CONTROL;
                if (action != SQLITE_TRANSACTION && action != SQLITE_SAVEPOINT) {
                    obj = NULL;
                }
            } else {
                obj = NULL;
            }
            break;
    }

    xsql_statement_inspection *r = cap->result;
    if (r->access_count >= cap->max_events) {
        cap->failure = INSP_FAIL_LIMIT;
        return SQLITE_DENY;
    }

    const char *s_schema = schema ? schema : "";
    const char *s_obj    = obj ? obj : "";
    const char *s_col    = col ? col : "";
    const char *s_arg    = arg ? arg : "";
    const char *s_origin = trigger ? trigger : "";

    size_t add_bytes = strlen(s_schema) + strlen(s_obj) + strlen(s_col) +
                       strlen(s_arg) + strlen(s_origin);
    if (add_bytes > cap->max_text_bytes - cap->text_bytes) {
        cap->failure = INSP_FAIL_LIMIT;
        return SQLITE_DENY;
    }
    cap->text_bytes += add_bytes;

    if (r->access_count == r->access_cap) {
        size_t ncap = r->access_cap ? r->access_cap * 2 : 8;
        size_t bytes = 0;
        if (!xsqlc_mul_ok(ncap, sizeof(*r->accesses), &bytes)) {
            cap->failure = INSP_FAIL_OOM;
            return SQLITE_DENY;
        }
        owned_access *grown =
            (owned_access *)xsqlc_realloc(r->accesses, bytes);
        if (!grown) {
            cap->failure = INSP_FAIL_OOM;
            return SQLITE_DENY;
        }
        r->accesses = grown;
        r->access_cap = ncap;
    }

    owned_access *oa = &r->accesses[r->access_count];
    memset(oa, 0, sizeof(*oa));
    oa->schema   = xsqlc_strdup(s_schema);
    oa->object   = xsqlc_strdup(s_obj);
    oa->column   = xsqlc_strdup(s_col);
    oa->argument = xsqlc_strdup(s_arg);
    oa->origin   = xsqlc_strdup(s_origin);
    if (!oa->schema || !oa->object || !oa->column || !oa->argument ||
        !oa->origin) {
        xsqlc_free(oa->schema);
        xsqlc_free(oa->object);
        xsqlc_free(oa->column);
        xsqlc_free(oa->argument);
        xsqlc_free(oa->origin);
        cap->failure = INSP_FAIL_OOM;
        return SQLITE_DENY;
    }
    oa->pub.kind = kind;
    oa->pub.sqlite_action = action;
    oa->pub.schema = oa->schema;
    oa->pub.object = oa->object;
    oa->pub.column = oa->column;
    oa->pub.argument = oa->argument;
    oa->pub.origin = oa->origin;
    r->access_count++;

    if (action == SQLITE_PRAGMA || !policy_allows(cap->policy, &oa->pub)) {
        cap->failure =
            (kind == XSQL_ACCESS_UNKNOWN) ? INSP_FAIL_UNKNOWN : INSP_FAIL_DENIED;
        return SQLITE_DENY;
    }
    return SQLITE_OK;
}

static xsql_statement_inspection *alloc_inspection(void) {
    xsql_statement_inspection *r =
        (xsql_statement_inspection *)xsqlc_malloc(sizeof(*r));
    if (!r) {
        return NULL;
    }
    memset(r, 0, sizeof(*r));
    return r;
}

int xsql_db_inspect_statement(struct xsql_db *db, const char *sql,
                              const xsql_statement_inspection_opts *opts,
                              xsql_statement_inspection **out) {
    if (!out) {
        return XSQL_MISUSE;
    }
    *out = NULL;
    xsql_statement_inspection *r = alloc_inspection();
    if (!r) {
        return XSQL_NO_MEMORY;
    }
    *out = r;

    if (!db || !db->db) {
        xsqlc_str_set(&r->error, "Database not open");
        return XSQL_OK;
    }
    if (!sql) {
        xsqlc_str_set(&r->error, "Prepared SQL requires exactly one statement");
        return XSQL_OK;
    }

    size_t max_sql_bytes = XSQL_STATEMENT_INSPECTION_MAX_SQL_BYTES;
    size_t max_events = XSQL_STATEMENT_INSPECTION_MAX_EVENTS;
    size_t max_text_bytes = XSQL_STATEMENT_INSPECTION_MAX_TEXT_BYTES;
    int timeout_ms = XSQL_STATEMENT_INSPECTION_DEFAULT_TIMEOUT_MS;
    int (*should_cancel)(void *) = NULL;
    void *should_cancel_user = NULL;
    const xsql_statement_access_policy *policy = NULL;

    if (opts) {
        size_t sz = opts->struct_size ? opts->struct_size : sizeof(*opts);
        if (sz >= offsetof(xsql_statement_inspection_opts, max_sql_bytes) +
                      sizeof(opts->max_sql_bytes) &&
            opts->max_sql_bytes > 0) {
            max_sql_bytes = opts->max_sql_bytes;
        }
        if (sz >= offsetof(xsql_statement_inspection_opts, max_events) +
                      sizeof(opts->max_events) &&
            opts->max_events > 0) {
            max_events = opts->max_events;
        }
        if (sz >= offsetof(xsql_statement_inspection_opts, max_text_bytes) +
                      sizeof(opts->max_text_bytes) &&
            opts->max_text_bytes > 0) {
            max_text_bytes = opts->max_text_bytes;
        }
        if (sz >= offsetof(xsql_statement_inspection_opts, timeout_ms) +
                      sizeof(opts->timeout_ms) &&
            opts->timeout_ms != 0) {
            timeout_ms = opts->timeout_ms;
        }
        if (sz >= offsetof(xsql_statement_inspection_opts, should_cancel_user) +
                      sizeof(opts->should_cancel_user)) {
            should_cancel = opts->should_cancel;
            should_cancel_user = opts->should_cancel_user;
        }
        if (sz >= offsetof(xsql_statement_inspection_opts, policy) +
                      sizeof(opts->policy)) {
            policy = opts->policy;
        }
    }

    size_t sql_len = strlen(sql);
    if (sql_len > max_sql_bytes || sql_len > (size_t)INT_MAX) {
        xsqlc_str_set(&r->error, "Statement inspection SQL byte limit exceeded");
        return XSQL_OK;
    }
    if (timeout_ms < 0) {
        xsqlc_str_set(&r->error, "Invalid inspection timeout");
        return XSQL_OK;
    }
    if (policy && ((policy->table_count > 0 && !policy->tables) ||
                   (policy->function_count > 0 && !policy->functions))) {
        xsqlc_str_set(&r->error, "Invalid statement inspection policy");
        return XSQL_OK;
    }

    struct xsqlc_query_budget budget;
    memset(&budget, 0, sizeof(budget));
    budget.started_ms = xsqlc_mono_now_ms();
    budget.timeout_ms = timeout_ms;
    budget.cancel = should_cancel;
    budget.cancel_user = should_cancel_user;
    budget.parent = db->active_query;
    struct xsqlc_query_budget *const prev_active = db->active_query;
    db->active_query = &budget;

    if (xsqlc_budget_spent(&budget)) {
        db->active_query = prev_active;
        xsqlc_str_set(&r->error, budget.timed_out
                                     ? "Statement inspection timed out"
                                     : "Statement inspection cancelled");
        return XSQL_OK;
    }

    char *stmt_sql = NULL;
    char preflight_err[256];
    preflight_err[0] = '\0';
    int prc = xsqlc_collect_safe_prepared_statement(
        sql, sql_len, &stmt_sql, xsqlc_budget_progress_cb, &budget,
        preflight_err, sizeof(preflight_err));
    if (prc != XSQL_OK) {
        db->active_query = prev_active;
        if (prc == XSQL_NO_MEMORY) {
            xsql_statement_inspection_free(r);
            *out = NULL;
            return XSQL_NO_MEMORY;
        }
        if (xsqlc_budget_spent(&budget)) {
            xsqlc_str_set(&r->error, budget.timed_out
                                         ? "Statement inspection timed out"
                                         : "Statement inspection cancelled");
        } else {
            xsqlc_str_set(&r->error, preflight_err);
        }
        return XSQL_OK;
    }
    if (xsqlc_budget_spent(&budget)) {
        db->active_query = prev_active;
        xsqlc_free(stmt_sql);
        xsqlc_str_set(&r->error, budget.timed_out
                                     ? "Statement inspection timed out"
                                     : "Statement inspection cancelled");
        return XSQL_OK;
    }

    if (db->active_inspection != NULL) {
        db->active_query = prev_active;
        xsqlc_free(stmt_sql);
        xsqlc_str_set(&r->error, "Nested statement inspection is not supported");
        return XSQL_OK;
    }

    struct xsqlc_inspection_capture cap;
    memset(&cap, 0, sizeof(cap));
    cap.result = r;
    cap.max_events = max_events;
    cap.max_text_bytes = max_text_bytes;
    cap.policy = policy;

    // Preserve write-surface drop tracking and any thread-local authz denial.
    bool prev_drop = db->preparing_drop;
    size_t prev_drop_idx = db->preparing_drop_index;
    char *prev_denial =
        xsqlc_authz_denial_set() ? xsqlc_strdup(xsqlc_authz_denial()) : NULL;

    db->preparing_drop = false;
    db->active_inspection = &cap;
    xsqlc_clear_authz_denial();

    xsqlc_progress_guard progress_guard = {0};
    xsqlc_interrupt_guard interrupt_guard = {0};
    xsqlc_progress_guard_enter(&progress_guard, db->db, 1000,
                               xsqlc_budget_progress_cb, &budget);
    xsqlc_interrupt_guard_enter(&interrupt_guard, xsqlc_budget_vtab_interrupt,
                                &budget);

    sqlite3_stmt *raw = NULL;
    const char *tail = NULL;
    size_t stmt_len = strlen(stmt_sql);
    int rc = sqlite3_prepare_v2(db->db, stmt_sql, (int)stmt_len, &raw, &tail);
    bool readonly = raw ? (sqlite3_stmt_readonly(raw) != 0) : false;
    const char *prep_err = NULL;
    if (rc != SQLITE_OK) {
        prep_err = xsqlc_authz_denial_set() ? xsqlc_authz_denial()
                                            : sqlite3_errmsg(db->db);
    }
    char *prep_err_copy = prep_err ? xsqlc_strdup(prep_err) : NULL;
    int final_rc = raw ? sqlite3_finalize(raw) : SQLITE_OK;

    xsqlc_interrupt_guard_leave(&interrupt_guard);
    xsqlc_progress_guard_leave(&progress_guard);
    db->active_inspection = NULL;
    db->preparing_drop = prev_drop;
    db->preparing_drop_index = prev_drop_idx;
    if (prev_denial) {
        xsqlc_set_authz_denial(prev_denial);
        xsqlc_free(prev_denial);
    } else {
        xsqlc_clear_authz_denial();
    }
    db->active_query = prev_active;

    bool trailing_ok = true;
    if (rc == SQLITE_OK && tail) {
        size_t consumed = (size_t)(tail - stmt_sql);
        if (consumed < stmt_len &&
            xsqlc_skip_prepared_sql_trivia(stmt_sql, stmt_len, consumed) !=
                stmt_len) {
            trailing_ok = false;
        }
    }
    xsqlc_free(stmt_sql);

    r->readonly = readonly;
    bool classified_write = false;
    for (size_t i = 0; i < r->access_count; ++i) {
        xsql_statement_access_kind k = r->accesses[i].pub.kind;
        if (k == XSQL_ACCESS_INSERT || k == XSQL_ACCESS_UPDATE ||
            k == XSQL_ACCESS_DELETE || k == XSQL_ACCESS_SCHEMA ||
            k == XSQL_ACCESS_CONTROL) {
            classified_write = true;
            break;
        }
    }

    if (cap.failure == INSP_FAIL_OOM) {
        xsqlc_free(prep_err_copy);
        xsql_statement_inspection_free(r);
        *out = NULL;
        return XSQL_NO_MEMORY;
    }
    if (xsqlc_budget_spent(&budget) || rc == SQLITE_INTERRUPT) {
        xsqlc_str_set(&r->error, budget.timed_out
                                     ? "Statement inspection timed out"
                                     : "Statement inspection cancelled");
    } else if (cap.failure == INSP_FAIL_LIMIT) {
        xsqlc_str_set(&r->error,
                      "Statement inspection event/text limit exceeded");
    } else if (cap.failure == INSP_FAIL_DENIED) {
        xsqlc_str_set(&r->error, "Statement inspection access denied");
    } else if (cap.failure == INSP_FAIL_UNKNOWN) {
        xsqlc_str_set(&r->error, "Unknown statement inspection action");
    } else if (rc != SQLITE_OK) {
        xsqlc_str_set(&r->error, prep_err_copy ? prep_err_copy : "prepare failed");
    } else if (!raw || !trailing_ok || final_rc != SQLITE_OK) {
        xsqlc_str_set(&r->error,
                      "Statement inspection did not prepare one complete statement");
    } else if (!readonly && !classified_write) {
        xsqlc_str_set(&r->error, "Unclassified non-readonly statement");
    } else {
        r->complete = true;
    }

    xsqlc_free(prep_err_copy);
    return XSQL_OK;
}

bool xsql_statement_inspection_complete(const xsql_statement_inspection *insp) {
    return insp && insp->complete;
}

bool xsql_statement_inspection_readonly(const xsql_statement_inspection *insp) {
    return insp && insp->readonly;
}

const char *xsql_statement_inspection_error(
    const xsql_statement_inspection *insp) {
    return (insp && insp->error) ? insp->error : "";
}

size_t xsql_statement_inspection_access_count(
    const xsql_statement_inspection *insp) {
    return insp ? insp->access_count : 0;
}

const xsql_statement_access *xsql_statement_inspection_access(
    const xsql_statement_inspection *insp, size_t index) {
    if (!insp || index >= insp->access_count) {
        return NULL;
    }
    return &insp->accesses[index].pub;
}

void xsql_statement_inspection_free(xsql_statement_inspection *insp) {
    if (!insp) {
        return;
    }
    for (size_t i = 0; i < insp->access_count; ++i) {
        xsqlc_free(insp->accesses[i].schema);
        xsqlc_free(insp->accesses[i].object);
        xsqlc_free(insp->accesses[i].column);
        xsqlc_free(insp->accesses[i].argument);
        xsqlc_free(insp->accesses[i].origin);
    }
    xsqlc_free(insp->accesses);
    xsqlc_free(insp->error);
    xsqlc_free(insp);
}
