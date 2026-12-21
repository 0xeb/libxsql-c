// Copyright (c) 2024-2026 Elias Bachaalany
// SPDX-License-Identifier: LicenseRef-Human-Origin-Source-1.0
//
// This file is licensed under the Human-Origin Source License v1.0.
// See LICENSE.
//
// url_host.h — render a bind address as the host part of an http:// URL. Used by
// the HTTP server, the client and the banners. All results are heap strings
// released with xsql_free() (NULL on OOM).
//
// Feature-gated with the rest of the thin client (built under
// XSQL_HAS_THINCLIENT); no-op stubs otherwise.

#ifndef XSQLC_URL_HOST_H
#define XSQLC_URL_HOST_H

#include <libxsqlc/common.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef XSQL_HAS_THINCLIENT

// Empty/NULL host => "127.0.0.1".
XSQL_API char *xsql_normalize_url_host(const char *host);
// Normalize then bracket a bare IPv6 literal ("::1" => "[::1]").
XSQL_API char *xsql_format_url_host(const char *host);
// The host a client should dial for a server bound to `bind_host`: a wildcard
// bind (0.0.0.0, ::) is not dialable, so it maps to its loopback (127.0.0.1,
// [::1]); anything else is xsql_format_url_host.
XSQL_API char *xsql_format_connect_url_host(const char *bind_host);

#else  // !XSQL_HAS_THINCLIENT

static inline char *xsql_normalize_url_host(const char *host) {
    (void)host;
    return NULL;
}
static inline char *xsql_format_url_host(const char *host) {
    (void)host;
    return NULL;
}
static inline char *xsql_format_connect_url_host(const char *bind_host) {
    (void)bind_host;
    return NULL;
}

#endif  // XSQL_HAS_THINCLIENT

#ifdef __cplusplus
} // extern "C"
#endif

#endif // XSQLC_URL_HOST_H
