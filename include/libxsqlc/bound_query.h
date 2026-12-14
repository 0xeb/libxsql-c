// Copyright (c) 2024-2026 Elias Bachaalany
// SPDX-License-Identifier: LicenseRef-Human-Origin-Source-1.0
//
// This file is licensed under the Human-Origin Source License v1.0.
// See LICENSE.
//
// bound_query.h — wire codec and request builder for xsql.bound-query.v1.

#ifndef XSQLC_BOUND_QUERY_H
#define XSQLC_BOUND_QUERY_H

#include <libxsqlc/common.h>
#include <libxsqlc/database.h>
#include <libxsqlc/status.h>

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define XSQL_BOUND_QUERY_PROTOCOL "xsql.bound-query.v1"

typedef struct xsql_bound_query_request_opts {
    size_t      struct_size;      // sizeof(xsql_bound_query_request_opts), or 0
    const char *expected_source;  // NULL => omitted; nonempty opaque string when set
    bool        has_include_sql;  // true => emit "include_sql" field
    bool        include_sql;      // value for "include_sql" when has_include_sql
} xsql_bound_query_request_opts;

// Encode `params[0..count)` as the canonical xsql.bound-query.v1 JSON array.
// On success returns XSQL_OK and stores heap JSON in *out_json (free with
// xsql_free()). On error sets *out_error (if non-NULL; free with xsql_free()).
XSQL_API int xsql_encode_query_parameters(const xsql_param *params,
                                          size_t count,
                                          char **out_json,
                                          char **out_error);

// Decode a xsql.bound-query.v1 JSON array into a heap-owned parameter array.
// Release the decoded array and its copied text/blob buffers with
// xsql_free_query_parameters(). Invalid input never echoes raw values into
// *out_error.
XSQL_API int xsql_decode_query_parameters(const char *json,
                                          xsql_param **out_params,
                                          size_t *out_count,
                                          char **out_error);

// Free a parameter array returned by xsql_decode_query_parameters().
XSQL_API void xsql_free_query_parameters(xsql_param *params, size_t count);

// Build a complete xsql.bound-query.v1 JSON request object string.
// Free *out_json (and *out_error on error) with xsql_free().
XSQL_API int xsql_make_bound_query_request(
    const char *sql,
    const xsql_param *params,
    size_t count,
    const xsql_bound_query_request_opts *opts,
    char **out_json,
    char **out_error);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // XSQLC_BOUND_QUERY_H
