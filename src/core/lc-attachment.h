/*
 * lc-attachment.h - Boxed type for message attachments
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

#define LC_TYPE_ATTACHMENT (lc_attachment_get_type())

GType lc_attachment_get_type(void) G_GNUC_CONST;

/**
 * lc_attachment_new:
 * @kind: the type of attachment
 * @filename: (nullable): the original filename
 * @mime_type: (nullable): the MIME type (e.g. "image/png")
 * @url: (nullable): a URL where the attachment can be fetched
 * @file_path: (nullable): a local filesystem path to the attachment
 * @size: the file size in bytes, or -1 if unknown
 *
 * Creates a new #LcAttachment representing a file or media item
 * associated with a message. At least one of @url or @file_path
 * should be set so the attachment can be retrieved.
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
);

/**
 * lc_attachment_copy:
 * @attachment: an #LcAttachment
 *
 * Creates a deep copy of @attachment.
 *
 * Returns: (transfer full): a copy of @attachment
 */
LcAttachment * lc_attachment_copy(const LcAttachment *attachment);

/**
 * lc_attachment_free:
 * @attachment: (nullable): an #LcAttachment, or %NULL
 *
 * Frees the memory associated with @attachment. If @attachment is
 * %NULL, this function does nothing.
 */
void lc_attachment_free(LcAttachment *attachment);

/**
 * lc_attachment_get_kind:
 * @attachment: an #LcAttachment
 *
 * Returns the kind (type) of this attachment.
 *
 * Returns: the #LcAttachmentKind
 */
LcAttachmentKind lc_attachment_get_kind(const LcAttachment *attachment);

/**
 * lc_attachment_get_filename:
 * @attachment: an #LcAttachment
 *
 * Returns the original filename of the attachment.
 *
 * Returns: (transfer none) (nullable): the filename
 */
const gchar * lc_attachment_get_filename(const LcAttachment *attachment);

/**
 * lc_attachment_get_mime_type:
 * @attachment: an #LcAttachment
 *
 * Returns the MIME type of the attachment.
 *
 * Returns: (transfer none) (nullable): the MIME type
 */
const gchar * lc_attachment_get_mime_type(const LcAttachment *attachment);

/**
 * lc_attachment_get_url:
 * @attachment: an #LcAttachment
 *
 * Returns the URL where this attachment can be fetched.
 *
 * Returns: (transfer none) (nullable): the URL
 */
const gchar * lc_attachment_get_url(const LcAttachment *attachment);

/**
 * lc_attachment_get_file_path:
 * @attachment: an #LcAttachment
 *
 * Returns the local filesystem path to this attachment.
 *
 * Returns: (transfer none) (nullable): the file path
 */
const gchar * lc_attachment_get_file_path(const LcAttachment *attachment);

/**
 * lc_attachment_get_size:
 * @attachment: an #LcAttachment
 *
 * Returns the file size in bytes, or -1 if unknown.
 *
 * Returns: the size in bytes, or -1
 */
gint64 lc_attachment_get_size(const LcAttachment *attachment);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcAttachment, lc_attachment_free)

G_END_DECLS
