/*
 * lc-image-file.c - A picture file a model can be shown
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include <libreclaw.h>

#include "util/lc-guarded-file.h"
#include "util/lc-image-file.h"

#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define BE16(p) (((guint)(p)[0] << 8) | (guint)(p)[1])
#define LE16(p) (((guint)(p)[1] << 8) | (guint)(p)[0])
#define LE24(p) (((guint)(p)[2] << 16) | LE16(p))
#define BE32(p) (((guint)BE16(p) << 16) | BE16((p) + 2))

/* A JPEG's size is in its frame header, behind segments of any length. */
static gboolean
jpeg_size(const guint8 *data, gsize length, guint *width, guint *height)
{
    gsize at = 2;

    while (at + 4 <= length) {
        guint8 marker;

        if (data[at] != 0xff)
            return FALSE;
        marker = data[at + 1];
        if (marker == 0xff) {               /* padding */
            at++;
            continue;
        }
        /* SOF0 to SOF15, without DHT, JPG and DAC */
        if (marker >= 0xc0 && marker <= 0xcf &&
            marker != 0xc4 && marker != 0xc8 && marker != 0xcc) {
            if (at + 9 > length)
                return FALSE;
            *height = BE16(data + at + 5);
            *width  = BE16(data + at + 7);
            return TRUE;
        }
        /* The picture itself, or the end: no frame header came before. */
        if (marker == 0xda || marker == 0xd9)
            return FALSE;
        at += 2 + (gsize)BE16(data + at + 2);
    }

    return FALSE;
}

/* A WebP's is in its first chunk, one layout for each of its three kinds. */
static gboolean
webp_size(const guint8 *data, gsize length, guint *width, guint *height)
{
    if (length < 30)
        return FALSE;

    if (memcmp(data + 12, "VP8X", 4) == 0) {
        *width  = LE24(data + 24) + 1;
        *height = LE24(data + 27) + 1;
        return TRUE;
    }
    if (memcmp(data + 12, "VP8L", 4) == 0 && data[20] == 0x2f) {
        guint bits = LE16(data + 21) | ((guint)LE16(data + 23) << 16);

        *width  = (bits & 0x3fff) + 1;
        *height = ((bits >> 14) & 0x3fff) + 1;
        return TRUE;
    }
    if (memcmp(data + 12, "VP8 ", 4) == 0 &&
        data[23] == 0x9d && data[24] == 0x01 && data[25] == 0x2a) {
        *width  = LE16(data + 26) & 0x3fff;
        *height = LE16(data + 28) & 0x3fff;
        return TRUE;
    }

    return FALSE;
}

gboolean
lc_image_file_sniff(
    const guint8  *data,
    gsize          length,
    const gchar  **mime_type,
    guint         *width,
    guint         *height
){
    if (data == NULL || length < 12)
        return FALSE;

    if (memcmp(data, "\x89PNG\r\n\x1a\n", 8) == 0) {
        if (length < 24 || memcmp(data + 12, "IHDR", 4) != 0)
            return FALSE;
        *mime_type = "image/png";
        *width  = BE32(data + 16);
        *height = BE32(data + 20);
    } else if (data[0] == 0xff && data[1] == 0xd8 && data[2] == 0xff) {
        *mime_type = "image/jpeg";
        if (!jpeg_size(data, length, width, height))
            return FALSE;
    } else if (memcmp(data, "GIF87a", 6) == 0 ||
               memcmp(data, "GIF89a", 6) == 0) {
        *mime_type = "image/gif";
        *width  = LE16(data + 6);
        *height = LE16(data + 8);
    } else if (memcmp(data, "RIFF", 4) == 0 &&
               memcmp(data + 8, "WEBP", 4) == 0) {
        *mime_type = "image/webp";
        if (!webp_size(data, length, width, height))
            return FALSE;
    } else {
        return FALSE;
    }

    return *width > 0 && *height > 0;
}

AiImage *
lc_image_file_load(const gchar *path, GError **error)
{
    g_autoptr(GByteArray) held = NULL;
    g_autoptr(GBytes) bytes = NULL;
    g_autofd gint fd = -1;
    struct stat info;
    const gchar *mime_type = NULL;
    guint width = 0;
    guint height = 0;

    g_return_val_if_fail(path != NULL, NULL);

    /* Not blocked by a FIFO, and the file looked at is the file read. */
    fd = lc_guarded_open(path, O_RDONLY | O_NONBLOCK, 0);
    if (fd < 0 || fstat(fd, &info) != 0) {
        gint saved = errno;

        g_set_error(error, G_FILE_ERROR,
                    g_file_error_from_errno(saved),
                    "it cannot be opened: %s", g_strerror(saved));
        return NULL;
    }
    if (!S_ISREG(info.st_mode)) {
        g_set_error_literal(error, G_FILE_ERROR, G_FILE_ERROR_FAILED,
                            "it is not a regular file");
        return NULL;
    }

    /* One byte over the limit says enough; the rest is never read. */
    held = g_byte_array_new();
    while (held->len <= LC_IMAGE_FILE_MAX_BYTES) {
        guint8 chunk[65536];
        gssize got = read(fd, chunk,
                          MIN(sizeof chunk,
                              LC_IMAGE_FILE_MAX_BYTES + 1 - held->len));

        if (got < 0 && errno == EINTR)
            continue;
        if (got < 0) {
            gint saved = errno;

            g_set_error(error, G_FILE_ERROR,
                        g_file_error_from_errno(saved),
                        "it cannot be read: %s", g_strerror(saved));
            return NULL;
        }
        if (got == 0)
            break;
        g_byte_array_append(held, chunk, (guint)got);
    }
    if (held->len > LC_IMAGE_FILE_MAX_BYTES) {
        g_set_error(error, G_FILE_ERROR, G_FILE_ERROR_FAILED,
                    "it is over %" G_GSIZE_FORMAT " kB",
                    LC_IMAGE_FILE_MAX_BYTES / 1000);
        return NULL;
    }

    if (!lc_image_file_sniff(held->data, held->len, &mime_type,
                             &width, &height)) {
        g_set_error_literal(error, G_FILE_ERROR, G_FILE_ERROR_FAILED,
                            "it is not a PNG, JPEG, GIF or WebP picture");
        return NULL;
    }
    if (width > LC_IMAGE_FILE_MAX_SIDE || height > LC_IMAGE_FILE_MAX_SIDE) {
        g_set_error(error, G_FILE_ERROR, G_FILE_ERROR_FAILED,
                    "it is %u by %u, and %d is the most a side may have",
                    width, height, LC_IMAGE_FILE_MAX_SIDE);
        return NULL;
    }

    bytes = g_byte_array_free_to_bytes(g_steal_pointer(&held));

    return ai_image_new_from_bytes(bytes, mime_type);
}
