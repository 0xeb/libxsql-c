// Copyright (c) 2024-2026 Elias Bachaalany
// SPDX-License-Identifier: LicenseRef-Human-Origin-Source-1.0
//
// This file is licensed under the Human-Origin Source License v1.0.
// See LICENSE.

// statement_sql.h — safe single-statement SQL preflight and O(N) script split.
// PRIVATE: under src/internal, never installed.

#ifndef XSQLC_INTERNAL_STATEMENT_SQL_H
#define XSQLC_INTERNAL_STATEMENT_SQL_H

#include <stdbool.h>
#include <stddef.h>

size_t xsqlc_skip_prepared_sql_trivia(const char *sql, size_t len, size_t pos);
bool   xsqlc_prepared_sql_is_pragma(const char *sql, size_t len);

// Validate and extract exactly one non-PRAGMA, NUL-free SQL statement.
// On success returns XSQL_OK and stores a heap string in *out_stmt (free with
// xsqlc_free). Returns XSQL_INTERRUPT if `interrupted(user)` trips,
// XSQL_NO_MEMORY on OOM, or XSQL_ERROR with a message written into err_buf.
int xsqlc_collect_safe_prepared_statement(const char *sql, size_t len,
                                          char **out_stmt,
                                          int (*interrupted)(void *),
                                          void *user,
                                          char *err_buf, size_t err_size);

// Single-pass O(N) SQL statement splitter using sqlite3_complete only at
// unquoted ';' delimiters. Same output contract as xsql_script_split.
int xsqlc_split_sql_statements(const char *script, char ***out, size_t *count);

#endif  // XSQLC_INTERNAL_STATEMENT_SQL_H
