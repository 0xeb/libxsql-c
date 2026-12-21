// Copyright (c) 2024-2026 Elias Bachaalany
// SPDX-License-Identifier: LicenseRef-Human-Origin-Source-1.0
//
// This file is licensed under the Human-Origin Source License v1.0.
// See LICENSE.
//
// clipboard.h — put text on the system clipboard (Windows clipboard, macOS
// `pbcopy`; no-op elsewhere), with a test override. What to copy is the
// caller's business.
//
// Feature-gated with the rest of the thin client (built under
// XSQL_HAS_THINCLIENT); no-op stubs otherwise.

#ifndef XSQLC_CLIPBOARD_H
#define XSQLC_CLIPBOARD_H

#include <libxsqlc/common.h>

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef XSQL_HAS_THINCLIENT

// Copy UTF-8 `text` to the clipboard (Windows clipboard; macOS via `pbcopy`).
// Returns false on other platforms, on empty text, or on any copy failure. A
// test override (below) intercepts it.
XSQL_API bool xsql_copy_text_to_clipboard(const char *text);
// Install a test override for xsql_copy_text_to_clipboard (NULL clears it).
XSQL_API void xsql_set_clipboard_copy_override(bool (*fn)(const char *text,
                                                          void *user),
                                               void *user);

#else  // !XSQL_HAS_THINCLIENT

static inline bool xsql_copy_text_to_clipboard(const char *text) {
    (void)text;
    return false;
}
static inline void xsql_set_clipboard_copy_override(bool (*fn)(const char *text,
                                                              void *user),
                                                    void *user) {
    (void)fn; (void)user;
}

#endif  // XSQL_HAS_THINCLIENT

#ifdef __cplusplus
} // extern "C"
#endif

#endif // XSQLC_CLIPBOARD_H
