/*
 * lc-image-file.h - A picture file a model can be shown
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * A provider refuses the whole request over one picture it cannot take,
 * and a CLI's conversation keeps every picture it was sent: one bad file
 * would fail that turn and every later one.  So what a file is comes from
 * its content, never from its name or what a sender called it, and only
 * what every provider is known to take is shown.  Anything else is still
 * there for the model to open by its path.
 */

#pragma once

#ifndef __GI_SCANNER__

#include <ai-glib.h>
#include <glib.h>

G_BEGIN_DECLS

/*
 * 5 MB in base64, the least a provider of Claude models takes (Amazon
 * Bedrock); others take more.
 */
#define LC_IMAGE_FILE_MAX_BYTES  ((gsize)3750 * 1000)

/*
 * A Claude request with more than 20 pictures refuses one with a longer
 * side, and a conversation's earlier pictures count.
 */
#define LC_IMAGE_FILE_MAX_SIDE   (3000)

/* What one message may show, all together. */
#define LC_IMAGE_FILE_MAX_COUNT  (8)
#define LC_IMAGE_FILE_MAX_TOTAL  ((gsize)15 * 1000 * 1000)

/* What @data is, from its first bytes; FALSE when it is no PNG, JPEG, GIF
 * or WebP picture, or its size cannot be read. */
gboolean   lc_image_file_sniff (const guint8  *data,
                                gsize          length,
                                const gchar  **mime_type,
                                guint         *width,
                                guint         *height);

/* (transfer full) (nullable): the picture, or why not. */
AiImage  * lc_image_file_load  (const gchar   *path,
                                GError       **error);

G_END_DECLS

#endif /* __GI_SCANNER__ */
