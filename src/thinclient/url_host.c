// Copyright (c) 2024-2026 Elias Bachaalany
// SPDX-License-Identifier: LicenseRef-Human-Origin-Source-1.0
//
// This file is licensed under the Human-Origin Source License v1.0.
// See LICENSE.
//
// url_host.c — render a bind address as the host part of an http:// URL.

#include "libxsqlc/url_host.h"

#include "internal/internal.h"
#include "internal/strbuf.h"

#include <string.h>

char *xsql_normalize_url_host(const char *host) {
    if (!host || host[0] == '\0') {
        return xsqlc_strdup("127.0.0.1");
    }
    return xsqlc_strdup(host);
}

char *xsql_format_url_host(const char *host) {
    char *norm = xsql_normalize_url_host(host);
    if (!norm) {
        return NULL;
    }
    // Bracket a bare IPv6 literal (contains ':' and not already bracketed).
    if (norm[0] != '[' && strchr(norm, ':') != NULL) {
        xsqlc_strbuf sb;
        xsqlc_sb_init(&sb);
        xsqlc_sb_putc(&sb, '[');
        xsqlc_sb_append(&sb, norm);
        xsqlc_sb_putc(&sb, ']');
        xsqlc_free(norm);
        if (xsqlc_sb_oom(&sb)) {
            xsqlc_sb_free(&sb);
            return NULL;
        }
        return xsqlc_sb_detach(&sb);
    }
    return norm;
}

char *xsql_format_connect_url_host(const char *bind_host) {
    if (bind_host && strcmp(bind_host, "0.0.0.0") == 0) {
        return xsqlc_strdup("127.0.0.1");
    }
    if (bind_host &&
        (strcmp(bind_host, "::") == 0 || strcmp(bind_host, "[::]") == 0)) {
        return xsqlc_strdup("[::1]");
    }
    return xsql_format_url_host(bind_host);
}
