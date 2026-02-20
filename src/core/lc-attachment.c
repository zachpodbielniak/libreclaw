/*
 * lc-attachment.c - Boxed type for message attachments
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

/**
 * _LcAttachment:
 *
 * An immutable description of a file or media item attached to a
 * message. Carries metadata (kind, filename, MIME type, size) and
 * a reference to the content (URL or local file path).
 */
struct _LcAttachment
{
    LcAttachmentKind  kind;
    gchar            *filename;
    gchar            *mime_type;
    gchar            *url;
    gchar            *file_path;
    gint64            size;
};

G_DEFINE_BOXED_TYPE(LcAttachment, lc_attachment,
                    lc_attachment_copy, lc_attachment_free)

/**
 * lc_attachment_new:
 * @kind: the type of attachment
 * @filename: (nullable): the original filename
 * @mime_type: (nullable): the MIME type (e.g. "image/png")
 * @url: (nullable): a URL where the attachment can be fetched
 * @file_path: (nullable): a local filesystem path to the attachment
 * @size: the file size in bytes, or -1 if unknown
 *
 * Creates a new #LcAttachment. All string arguments are copied
 * internally so the caller retains ownership of the originals.
 *
 * Returns: (transfer full): a new #LcAttachment
 */
LcAttachment *
lc_attachment_new(
    LcAttachmentKind  kind,
    const gchar      *filename,
    const gchar      *mime_type,
    const gchar      *url,
    const gchar      *file_path,
    gint64            size
){
    LcAttachment *att;

    att = g_new0(LcAttachment, 1);
    att->kind      = kind;
    att->filename  = g_strdup(filename);
    att->mime_type = g_strdup(mime_type);
    att->url       = g_strdup(url);
    att->file_path = g_strdup(file_path);
    att->size      = size;

    return att;
}

/**
 * lc_attachment_copy:
 * @attachment: an #LcAttachment
 *
 * Creates a deep copy of @attachment.
 *
 * Returns: (transfer full): a copy of @attachment
 */
LcAttachment *
lc_attachment_copy(const LcAttachment *attachment)
{
    g_return_val_if_fail(attachment != NULL, NULL);

    return lc_attachment_new(
        attachment->kind,
        attachment->filename,
        attachment->mime_type,
        attachment->url,
        attachment->file_path,
        attachment->size
    );
}

/**
 * lc_attachment_free:
 * @attachment: (nullable): an #LcAttachment, or %NULL
 *
 * Frees the memory associated with @attachment. Safe to call
 * with %NULL.
 */
void
lc_attachment_free(LcAttachment *attachment)
{
    if (attachment == NULL)
        return;

    g_free(attachment->filename);
    g_free(attachment->mime_type);
    g_free(attachment->url);
    g_free(attachment->file_path);
    g_free(attachment);
}

LcAttachmentKind
lc_attachment_get_kind(const LcAttachment *attachment)
{
    g_return_val_if_fail(attachment != NULL, LC_ATTACHMENT_KIND_FILE);
    return attachment->kind;
}

const gchar *
lc_attachment_get_filename(const LcAttachment *attachment)
{
    g_return_val_if_fail(attachment != NULL, NULL);
    return attachment->filename;
}

const gchar *
lc_attachment_get_mime_type(const LcAttachment *attachment)
{
    g_return_val_if_fail(attachment != NULL, NULL);
    return attachment->mime_type;
}

const gchar *
lc_attachment_get_url(const LcAttachment *attachment)
{
    g_return_val_if_fail(attachment != NULL, NULL);
    return attachment->url;
}

const gchar *
lc_attachment_get_file_path(const LcAttachment *attachment)
{
    g_return_val_if_fail(attachment != NULL, NULL);
    return attachment->file_path;
}

gint64
lc_attachment_get_size(const LcAttachment *attachment)
{
    g_return_val_if_fail(attachment != NULL, -1);
    return attachment->size;
}
