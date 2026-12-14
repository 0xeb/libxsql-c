// Copyright (c) 2024-2026 Elias Bachaalany
// SPDX-License-Identifier: LicenseRef-Human-Origin-Source-1.0
//
// This file is licensed under the Human-Origin Source License v1.0.
// See LICENSE.

// internal.h — shared declarations for libxsql-c compilation units.
//
// PRIVATE: this header lives under src/internal, is never installed, and is
// included only by .c files in this library. It centralizes the allocator so
// that everything a consumer releases with xsql_free() was allocated by the
// matching internal allocator (single allocator boundary — important across a
// future DLL split), plus the small shared string/error helpers and the two
// handle-wrapper layouts.

#ifndef XSQLC_INTERNAL_H
#define XSQLC_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Forward declarations so this header never forces <sqlite3.h> on its includers.
struct sqlite3;
struct sqlite3_stmt;

// Overflow-safe `count * size`. Writes the product to *out and returns true when
// it fits a size_t; returns false (leaving *out untouched) when it would wrap.
// Use at every allocation-sizing multiply where either factor is data/engine-
// driven, so a pathological count/size can never silently under-allocate.
static inline bool xsqlc_mul_ok(size_t count, size_t size, size_t *out) {
    if (size != 0 && count > ((size_t)-1) / size) {
        return false;
    }
    *out = count * size;
    return true;
}

// Allocator wrappers behind the public xsql_free() boundary. Backed by the
// vendored SQLite allocator (sqlite3_malloc/realloc/free) so allocations and
// frees always route through one heap, regardless of the C runtime a consumer
// links. Any pointer a public API documents as "free with xsql_free" MUST be
// produced by xsqlc_malloc/xsqlc_realloc.
void *xsqlc_malloc(size_t size);
void *xsqlc_realloc(void *ptr, size_t size);
void  xsqlc_free(void *ptr);

#if defined(XSQLC_TEST_ALLOC_HOOKS)
// Private test-only allocation fault injection. `countdown == 0` fails the next
// xsqlc_malloc/xsqlc_realloc call; positive values fail after that many
// successful checked allocations. Not declared in any installed header.
void xsqlc_test_alloc_fail_after(long long countdown);
void xsqlc_test_alloc_fail_reset(void);
#endif

// Duplicate a NUL-terminated string with xsqlc_malloc (NULL in -> NULL out;
// returns NULL on allocation failure). Free with xsqlc_free / xsql_free.
char *xsqlc_strdup(const char *s);

// Replace a heap-owned error slot: frees the current *slot and stores a fresh
// copy of `s` (or NULL when `s` is NULL). On allocation failure the slot is
// cleared to NULL rather than left dangling. Callers read the slot as
// `*slot ? *slot : ""`.
void xsqlc_str_set(char **slot, const char *s);

// ---------------------------------------------------------------------------
// Handle layouts (shared between database.c / statement.c / function.c /
// aggregate.c). Kept here rather than pimpl'd because the whole library is one
// static archive and several TUs cooperate on the same handles.
// ---------------------------------------------------------------------------

// One registered vtable's write capabilities, keyed by schema + SQL table name.
// Consulted by the prepare-time write-surface authorizer (unsupported-write-surface handling).
typedef struct {
    char *schema;      // heap (xsqlc); canonical SQLite schema name
    char *table;       // heap (xsqlc); SQL table name the authorizer sees
    bool  insertable;
    bool  deletable;
    char **writable_columns;
    size_t writable_column_count;
    size_t writable_column_cap;
} xsqlc_write_surface;

// One cached-table module registration on one connection: the sqlite3 module's
// client data (so xCreate/xConnect reach `def`) and the entry that
// xsql_db_invalidate_cached_tables() walks. Freed by the module destructor,
// which SQLite runs when it drops the module (re-registration, xsql_close).
typedef struct xsqlc_cached_binding {
    const struct xsql_cached_table *def;    // borrowed; caller-owned
    struct xsql_db                 *owner;  // NULL once the connection is gone
} xsqlc_cached_binding;

struct xsql_db {
    struct sqlite3 *db;          // NULL once closed
    char           *last_error;  // heap (xsqlc); NULL means "" (no error)
    // Growable write-surface registry (see xsqlc_db_record_write_surface). The
    // authorizer, installed on `db`, denies an unsupported INSERT/UPDATE/DELETE at
    // prepare time — including the 0-row case that never reaches xUpdate.
    xsqlc_write_surface *write_surfaces;
    size_t               write_surface_count;
    size_t               write_surface_cap;
    bool                 preparing_drop;
    size_t               preparing_drop_index;
    struct xsql_db      *registry_next;
    // Every live cached-table module registration on this connection (see
    // xsqlc_cached_binding). Guarded by the connection's own mutex.
    xsqlc_cached_binding **cached_bindings;
    size_t                 cached_binding_count;
    size_t                 cached_binding_cap;
    // Innermost guarded xsql_db_query* call running on this connection (a
    // query nested in it links to it and stays inside its budget). result.c.
    struct xsqlc_query_budget *active_query;
    // Row writes accepted by this connection's counting virtual tables
    // (xsql_db_vtab_write_count). Bumped and read under the connection mutex.
    uint64_t               vtab_write_count;
    // Active prepare-only statement inspection capture (statement_inspection.c).
    struct xsqlc_inspection_capture *active_inspection;
};

// Hook invoked by xsqlc_write_surface_authorizer when active_inspection != NULL.
int xsqlc_inspection_authorize(struct xsqlc_inspection_capture *cap, int action,
                               const char *a1, const char *a2,
                               const char *db_name, const char *trigger);

// Record one accepted virtual-table row write on `owner` (no-op when the table
// opted out with counts_as_write(false), or when there is no owner). Called by
// the index/cached/generator xUpdate paths after a successful write.
void xsqlc_note_vtab_write(struct xsql_db *owner, bool counts_as_write);

// Concrete write surfaces are tracked by successful xCreate/xConnect/xDestroy
// callbacks, so raw/qualified SQL and persistent reconnects are covered too.
struct xsql_db *xsqlc_db_from_sqlite(struct sqlite3 *sqlite);
int xsqlc_db_record_write_surface(struct xsql_db *db, const char *schema,
                                  const char *table, bool insertable,
                                  bool deletable);
int xsqlc_db_record_writable_column(struct xsql_db *db, const char *schema,
                                    const char *table, const char *column);
void xsqlc_db_remove_write_surface(struct xsql_db *db, const char *schema,
                                   const char *table);

// Cached-table registration bookkeeping (database.c). Add returns an
// xsql_status; remove is a no-op for an unknown binding.
int xsqlc_db_add_cached_binding(struct xsql_db *db,
                                xsqlc_cached_binding *binding);
void xsqlc_db_remove_cached_binding(struct xsql_db *db,
                                    const xsqlc_cached_binding *binding);

struct xsql_stmt {
    struct sqlite3_stmt *stmt;       // NULL once finalized
    struct sqlite3      *db;         // borrowed, for error text
    char                *last_error; // heap (xsqlc); NULL means ""
};

// Wrap a freshly-prepared sqlite3_stmt in an xsql_stmt (heap; free via
// xsql_stmt_finalize). Returns NULL on allocation failure. Defined in
// statement.c so the wrapper layout stays owned there.
struct xsql_stmt *xsqlc_stmt_wrap(struct sqlite3_stmt *stmt,
                                  struct sqlite3 *db);

// One guarded query/inspection budget (defined here so result.c and
// statement_inspection.c share the same connection-wide active_query chain).
struct xsqlc_query_budget {
    long long   started_ms;
    int         timeout_ms;
    bool        timed_out;
    int       (*cancel)(void *user);
    void       *cancel_user;
    bool        cancelled;
    struct xsqlc_query_budget *parent;
};

long long xsqlc_mono_now_ms(void);
bool      xsqlc_budget_spent(struct xsqlc_query_budget *st);
int       xsqlc_budget_progress_cb(void *user);
bool      xsqlc_budget_vtab_interrupt(void *user);

// Refcounted immutable prepared-statement extensions state (prepared_statement.c
// <-> statement_extensions.c), enabling zero-allocation freeze and adopt.
typedef struct xsqlc_prepared_state xsqlc_prepared_state;
void  xsqlc_prepared_state_retain(xsqlc_prepared_state *st);
void  xsqlc_prepared_state_release(xsqlc_prepared_state *st);
bool  xsqlc_prepared_state_empty(const xsqlc_prepared_state *st);
char *xsqlc_prepared_state_to_json(const xsqlc_prepared_state *st);

// Register the built-in aggregates (currently blob_concat) on a freshly-opened
// connection. Defined in aggregate.c; called from xsql_open. Returns an
// xsql_status.
int xsqlc_register_builtin_aggregates(struct xsql_db *db);

#endif // XSQLC_INTERNAL_H
