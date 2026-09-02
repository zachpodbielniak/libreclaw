/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * lc-secret.c - Values that have to be unguessable, and comparing them.
 */

#include "util/lc-secret.h"

#include "lc-error.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

/*
 * Read exactly @length bytes, or fail.
 *
 * read(2) on /dev/urandom is allowed to return short, and treating a
 * short read as success leaves the tail of a credential as whatever was
 * on the stack.
 */
static gboolean
read_fully(int fd, guint8 *buffer, gsize length)
{
    gsize filled = 0;

    while (filled < length) {
        ssize_t got = read(fd, buffer + filled, length - filled);

        if (got > 0) {
            filled += (gsize)got;
            continue;
        }

        if (got < 0 && errno == EINTR)
            continue;

        return FALSE;
    }

    return TRUE;
}

gchar *
lc_secret_new_hex(gsize bytes, GError **error)
{
    g_autofree guint8 *raw = NULL;
    GString *hex;
    int fd;
    gsize i;

    if (bytes == 0) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_API_BAD_REQUEST,
                            "a secret of no bytes is not a secret");
        return NULL;
    }

    fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);

    if (fd < 0) {
        g_set_error(error, LC_ERROR, LC_ERROR_API_AUTH,
                    "cannot open /dev/urandom: %s", g_strerror(errno));
        return NULL;
    }

    raw = g_malloc(bytes);

    if (!read_fully(fd, raw, bytes)) {
        int saved = errno;

        close(fd);
        g_set_error(error, LC_ERROR, LC_ERROR_API_AUTH,
                    "cannot read /dev/urandom: %s", g_strerror(saved));
        return NULL;
    }

    close(fd);

    hex = g_string_sized_new(bytes * 2);

    for (i = 0; i < bytes; i++)
        g_string_append_printf(hex, "%02x", raw[i]);

    /*
     * The buffer is wiped before it is freed.  It is about to be handed
     * back to the allocator, and a credential sitting in a reused heap
     * block is a credential in whatever reads that block next.
     */
    memset(raw, 0, bytes);

    return g_string_free(hex, FALSE);
}

gboolean
lc_secret_equals(const gchar *a, const gchar *b)
{
    gsize len_a;
    gsize len_b;
    gsize i;
    guint8 diff;

    if (a == NULL || b == NULL)
        return a == b;

    len_a = strlen(a);
    len_b = strlen(b);

    /*
     * The length difference is folded into the accumulator rather than
     * returned on, so a wrong-length guess costs the same as a
     * right-length one.  Both strings are still walked to their own
     * ends, with the shorter one's index wrapped so the loop does not
     * read past it.
     */
    diff = (guint8)((len_a ^ len_b) != 0);

    for (i = 0; i < len_a; i++)
        diff |= (guint8)(a[i] ^ b[len_b > 0 ? i % len_b : 0]);

    for (i = 0; i < len_b; i++)
        diff |= (guint8)(b[i] ^ a[len_a > 0 ? i % len_a : 0]);

    return diff == 0;
}
