// Copyright (c) 2024-2026 Elias Bachaalany
// SPDX-License-Identifier: LicenseRef-Human-Origin-Source-1.0
//
// This file is licensed under the Human-Origin Source License v1.0.
// See LICENSE.
//
// statement_extensions.h — validated, bounded provider metadata attached to a
// script statement result (`extensions` object on canonical JSON envelopes).

#ifndef XSQLC_STATEMENT_EXTENSIONS_H
#define XSQLC_STATEMENT_EXTENSIONS_H

#include <libxsqlc/common.h>
#include <libxsqlc/status.h>

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define XSQL_STATEMENT_EXTENSIONS_MAX_BYTES      ((size_t)65536)
#define XSQL_STATEMENT_EXTENSIONS_MAX_NAMESPACES ((size_t)16)
#define XSQL_STATEMENT_EXTENSIONS_MAX_DEPTH      ((size_t)16)
#define XSQL_STATEMENT_EXTENSIONS_MAX_NODES      ((size_t)4096)

typedef struct xsql_statement_extensions xsql_statement_extensions;

// Return true iff `name` is a valid versioned extension namespace
// (`[A-Za-z][A-Za-z0-9_.-]*\.v[1-9][0-9]*`, length <= 128).
XSQL_API bool xsql_is_valid_extension_name(const char *name);

// Allocate an empty mutable extensions bag. Free with
// xsql_statement_extensions_free(). Returns NULL only on OOM.
XSQL_API xsql_statement_extensions *xsql_statement_extensions_new(void);

// Release an extensions bag. NULL is a no-op.
XSQL_API void xsql_statement_extensions_free(xsql_statement_extensions *ext);

XSQL_API bool xsql_statement_extensions_empty(
    const xsql_statement_extensions *ext);

XSQL_API bool xsql_statement_extensions_is_frozen(
    const xsql_statement_extensions *ext);

// Atomically validate and insert/replace namespace `name` with `json_object`
// (must parse to a JSON object within all depth/node/namespace/byte budgets).
// On failure leaves `ext` unchanged and writes a heap message into *out_error
// if non-NULL (free with xsql_free()).
XSQL_API int xsql_statement_extensions_set_json(
    xsql_statement_extensions *ext,
    const char *name,
    const char *json_object,
    char **out_error);

// Serialize the extensions bag as a compact JSON object ("{}" when empty).
// Free with xsql_free(). Returns NULL only on OOM.
XSQL_API char *xsql_statement_extensions_to_json(
    const xsql_statement_extensions *ext);

// Copy `src` into a new extensions bag. When `src` is frozen, the copy
// preserves frozen immutability; otherwise mutable entries are deep-copied.
XSQL_API int xsql_statement_extensions_copy(
    const xsql_statement_extensions *src,
    xsql_statement_extensions **out);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // XSQLC_STATEMENT_EXTENSIONS_H
