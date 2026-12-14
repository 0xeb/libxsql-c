// Copyright (c) 2024-2026 Elias Bachaalany
// SPDX-License-Identifier: LicenseRef-Human-Origin-Source-1.0
//
// This file is licensed under the Human-Origin Source License v1.0.
// See LICENSE.
//
// prepared_statement.h — experimental pre-allocated result publication carrier.
// Pre-reserves bounded opaque base64 slots before sealing, runs an executor
// with zero-allocation writer publication, revokes all writers on exit, and
// freezes immutable extensions for adoption into xsql_statement_extensions.

#ifndef XSQLC_PREPARED_STATEMENT_H
#define XSQLC_PREPARED_STATEMENT_H

#include <libxsqlc/common.h>
#include <libxsqlc/statement_extensions.h>

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum xsql_prepared_status {
    XSQL_PREPARED_OK                  = 0,
    XSQL_PREPARED_UNINITIALIZED       = 1,
    XSQL_PREPARED_INVALID_STATE       = 2,
    XSQL_PREPARED_SEALED              = 3,
    XSQL_PREPARED_INVALID_VALUE       = 4,
    XSQL_PREPARED_DUPLICATE_NAMESPACE = 5,
    XSQL_PREPARED_CAPACITY_EXCEEDED   = 6,
    XSQL_PREPARED_AGGREGATE_LIMIT     = 7,
    XSQL_PREPARED_WRITER_IN_USE       = 8,
    XSQL_PREPARED_REVOKED             = 9,
    XSQL_PREPARED_ALLOCATION_FAILURE  = 10,
    XSQL_PREPARED_INVALID_BYTES       = 11
} xsql_prepared_status;

typedef enum xsql_prepared_slot_state {
    XSQL_SLOT_MISSING                 = 0,
    XSQL_SLOT_PREPARED                = 1,
    XSQL_SLOT_ARMED                   = 2,
    XSQL_SLOT_DISPATCH_POSSIBLE       = 3,
    XSQL_SLOT_FINISHED                = 4,
    XSQL_SLOT_ABORTED_BEFORE_DISPATCH = 5,
    XSQL_SLOT_UNCERTAIN               = 6
} xsql_prepared_slot_state;

typedef enum xsql_prepared_outer_outcome {
    XSQL_OUTER_READY              = 0,
    XSQL_OUTER_RUNNING            = 1,
    XSQL_OUTER_SUCCESS            = 2,
    XSQL_OUTER_SQL_ERROR          = 3,
    XSQL_OUTER_EXECUTOR_EXCEPTION = 4
} xsql_prepared_outer_outcome;

typedef struct xsql_prepared_frame    xsql_prepared_frame;
typedef struct xsql_prepared_writer   xsql_prepared_writer;
typedef struct xsql_frozen_extensions xsql_frozen_extensions;

// Outer execution callback for xsql_prepared_frame_run(). Return true on
// success (XSQL_OUTER_SUCCESS), false on SQL error (XSQL_OUTER_SQL_ERROR).
typedef bool (*xsql_prepared_run_fn)(xsql_prepared_frame *frame, void *user);

XSQL_API xsql_prepared_frame *xsql_prepared_frame_new(void);
XSQL_API void xsql_prepared_frame_free(xsql_prepared_frame *frame);

XSQL_API xsql_prepared_status xsql_prepared_frame_initialize(
    xsql_prepared_frame *frame,
    const xsql_statement_extensions *baseline);

XSQL_API xsql_prepared_status xsql_prepared_frame_set_json(
    xsql_prepared_frame *frame,
    const char *name,
    const char *json_object);

XSQL_API xsql_prepared_status xsql_prepared_frame_prepare_opaque(
    xsql_prepared_frame *frame,
    const char *name,
    size_t capacity,
    const unsigned char *initial,
    size_t initial_len);

XSQL_API xsql_prepared_status xsql_prepared_frame_arm(
    xsql_prepared_frame *frame,
    const char *name,
    xsql_prepared_writer *writer);

XSQL_API xsql_prepared_status xsql_prepared_frame_run(
    xsql_prepared_frame *frame,
    xsql_prepared_run_fn fn,
    void *user);

XSQL_API xsql_prepared_status xsql_prepared_frame_freeze(
    xsql_prepared_frame *frame,
    xsql_frozen_extensions *out);

XSQL_API xsql_prepared_slot_state xsql_prepared_frame_slot_state(
    const xsql_prepared_frame *frame,
    const char *name);

XSQL_API xsql_prepared_outer_outcome xsql_prepared_frame_outcome(
    const xsql_prepared_frame *frame);

// Serialize the frame's current extensions tree as JSON (NULL if uninitialized
// or OOM). Free with xsql_free().
XSQL_API char *xsql_prepared_frame_extensions_to_json(
    const xsql_prepared_frame *frame);

XSQL_API xsql_prepared_writer *xsql_prepared_writer_new(void);
XSQL_API void xsql_prepared_writer_free(xsql_prepared_writer *writer);
XSQL_API xsql_prepared_status xsql_prepared_writer_begin_dispatch(
    xsql_prepared_writer *writer);
XSQL_API xsql_prepared_status xsql_prepared_writer_publish(
    xsql_prepared_writer *writer,
    const unsigned char *data,
    size_t len);
XSQL_API xsql_prepared_status xsql_prepared_writer_finish(
    xsql_prepared_writer *writer);
XSQL_API xsql_prepared_status xsql_prepared_writer_abort(
    xsql_prepared_writer *writer);

XSQL_API xsql_frozen_extensions *xsql_frozen_extensions_new(void);
XSQL_API void xsql_frozen_extensions_free(xsql_frozen_extensions *frozen);
XSQL_API bool xsql_frozen_extensions_empty(
    const xsql_frozen_extensions *frozen);
XSQL_API xsql_prepared_outer_outcome xsql_frozen_extensions_outcome(
    const xsql_frozen_extensions *frozen);
XSQL_API char *xsql_frozen_extensions_to_json(
    const xsql_frozen_extensions *frozen);

// Atomically move immutable frozen extensions into an empty, unfrozen
// xsql_statement_extensions destination.
XSQL_API xsql_prepared_status xsql_adopt_frozen_extensions(
    xsql_statement_extensions *destination,
    xsql_frozen_extensions *source);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // XSQLC_PREPARED_STATEMENT_H
