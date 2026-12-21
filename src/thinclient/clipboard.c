// Copyright (c) 2024-2026 Elias Bachaalany
// SPDX-License-Identifier: LicenseRef-Human-Origin-Source-1.0
//
// This file is licensed under the Human-Origin Source License v1.0.
// See LICENSE.
//
// clipboard.c — put text on the system clipboard, with a test override.
// Windows clipboard and a macOS pbcopy backend; no-op elsewhere.
// <windows.h> is pulled in only here (a .c file), never a shared header.

// macOS: popen/pclose are POSIX and are hidden by <stdio.h> under -std=c11's
// __STRICT_ANSI__; opt them back in before any include. (This branch compiles
// only on Apple.)
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#  define _DARWIN_C_SOURCE 1
#endif

#include "libxsqlc/clipboard.h"


#include <stdio.h>
#include <string.h>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

// ---------------------------------------------------------------------------
// Clipboard copy (Windows / macOS backends; no-op elsewhere) + test override
// ---------------------------------------------------------------------------

static bool (*g_clipboard_override)(const char *, void *);
static void *g_clipboard_override_user;

void xsql_set_clipboard_copy_override(bool (*fn)(const char *text, void *user),
                                      void *user) {
    g_clipboard_override = fn;
    g_clipboard_override_user = user;
}

#if defined(_WIN32)
static bool copy_text_windows(const char *text) {
    if (!text || text[0] == '\0') {
        return false;
    }
    int wide_len = MultiByteToWideChar(CP_UTF8, 0, text, -1, NULL, 0);
    if (wide_len <= 0) {
        return false;
    }
    if (!OpenClipboard(NULL)) {
        return false;
    }
    bool ok = false;
    if (EmptyClipboard()) {
        size_t bytes = (size_t)wide_len * sizeof(wchar_t);
        HGLOBAL handle = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (handle) {
            void *mem = GlobalLock(handle);
            if (mem) {
                MultiByteToWideChar(CP_UTF8, 0, text, -1, (wchar_t *)mem, wide_len);
                GlobalUnlock(handle);
                if (SetClipboardData(CF_UNICODETEXT, handle)) {
                    ok = true;
                } else {
                    GlobalFree(handle);
                }
            } else {
                GlobalFree(handle);
            }
        }
    }
    CloseClipboard();
    return ok;
}
#elif defined(__APPLE__)
// Pipe the UTF-8 text to the `pbcopy` utility. No Cocoa/Obj-C dependency.
static bool copy_text_macos(const char *text) {
    if (!text || text[0] == '\0') {
        return false;
    }
    FILE *pipe = popen("pbcopy", "w");
    if (!pipe) {
        return false;
    }
    size_t len = strlen(text);
    size_t written = fwrite(text, 1, len, pipe);
    int rc = pclose(pipe);
    return written == len && rc == 0;
}
#endif

bool xsql_copy_text_to_clipboard(const char *text) {
    if (g_clipboard_override) {
        return g_clipboard_override(text, g_clipboard_override_user);
    }
#if defined(_WIN32)
    return copy_text_windows(text);
#elif defined(__APPLE__)
    return copy_text_macos(text);
#else
    (void)text;
    return false;
#endif
}
