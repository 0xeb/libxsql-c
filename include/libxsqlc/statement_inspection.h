// Copyright (c) 2024-2026 Elias Bachaalany
// SPDX-License-Identifier: LicenseRef-Human-Origin-Source-1.0
//
// This file is licensed under the Human-Origin Source License v1.0.
// See LICENSE.
//
// statement_inspection.h — prepare-only SQL statement inspection returning a
// bounded authorizer trace of resolved tables, columns, functions, and actions.

#ifndef XSQLC_STATEMENT_INSPECTION_H
#define XSQLC_STATEMENT_INSPECTION_H

#include <libxsqlc/common.h>
#include <libxsqlc/status.h>

#include <stdbool.h>
#include <stddef.h>

struct xsql_db;

#ifdef __cplusplus
extern "C" {
#endif

#define XSQL_STATEMENT_INSPECTION_MAX_SQL_BYTES      ((size_t)65536)
#define XSQL_STATEMENT_INSPECTION_MAX_EVENTS         ((size_t)256)
#define XSQL_STATEMENT_INSPECTION_MAX_TEXT_BYTES     ((size_t)65536)
#define XSQL_STATEMENT_INSPECTION_DEFAULT_TIMEOUT_MS 1000

typedef enum xsql_statement_access_kind {
    XSQL_ACCESS_READ     = 0,
    XSQL_ACCESS_INSERT   = 1,
    XSQL_ACCESS_UPDATE   = 2,
    XSQL_ACCESS_DELETE   = 3,
    XSQL_ACCESS_FUNCTION = 4,
    XSQL_ACCESS_SCHEMA   = 5,
    XSQL_ACCESS_CONTROL  = 6,
    XSQL_ACCESS_UNKNOWN  = 7
} xsql_statement_access_kind;

typedef struct xsql_statement_access {
    xsql_statement_access_kind kind;
    int                        sqlite_action;
    const char                *schema;
    const char                *object;
    const char                *column;
    const char                *argument;
    const char                *origin;
} xsql_statement_access;

typedef struct xsql_statement_table_permission {
    const char *schema;       // NULL/"" => "main"
    const char *table;
    bool        allow_read;
    bool        allow_insert;
    bool        allow_update;
    bool        allow_delete;
} xsql_statement_table_permission;

typedef struct xsql_statement_access_policy {
    const xsql_statement_table_permission *tables;
    size_t                                 table_count;
    const char *const                     *functions;
    size_t                                 function_count;
} xsql_statement_access_policy;

typedef struct xsql_statement_inspection_opts {
    size_t                                struct_size;
    size_t                                max_sql_bytes;   // 0 => default 64 KiB
    size_t                                max_events;      // 0 => default 256
    size_t                                max_text_bytes;  // 0 => default 64 KiB
    int                                   timeout_ms;      // 0 => default 1000 ms
    int                                 (*should_cancel)(void *user);
    void                                 *should_cancel_user;
    const xsql_statement_access_policy   *policy;          // NULL => allow all classified
} xsql_statement_inspection_opts;

typedef struct xsql_statement_inspection xsql_statement_inspection;

// Prepare and finalize one SQL statement without stepping it.
// Only xsql_statement_inspection_complete(*out) == true is a proof.
// Returns XSQL_OK when *out was created (even when inspection itself reports
// complete == false with an error string), XSQL_MISUSE if `out` is NULL, or
// XSQL_NO_MEMORY on allocation failure. Free *out with
// xsql_statement_inspection_free().
XSQL_API int xsql_db_inspect_statement(
    struct xsql_db *db,
    const char *sql,
    const xsql_statement_inspection_opts *opts,
    xsql_statement_inspection **out);

XSQL_API bool   xsql_statement_inspection_complete(
    const xsql_statement_inspection *insp);
XSQL_API bool   xsql_statement_inspection_readonly(
    const xsql_statement_inspection *insp);
XSQL_API const char *xsql_statement_inspection_error(
    const xsql_statement_inspection *insp);
XSQL_API size_t xsql_statement_inspection_access_count(
    const xsql_statement_inspection *insp);
XSQL_API const xsql_statement_access *xsql_statement_inspection_access(
    const xsql_statement_inspection *insp, size_t index);
XSQL_API void   xsql_statement_inspection_free(
    xsql_statement_inspection *insp);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // XSQLC_STATEMENT_INSPECTION_H
