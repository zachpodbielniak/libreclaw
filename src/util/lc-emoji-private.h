/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * lc-emoji-private.h - The generated emoji table's row types.
 *
 * Only lc-emoji.c and the generated lc-emoji-table.c see these; the
 * public face of a row is the opaque #LcEmojiInfo in lc-emoji.h.
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

/* A row's qualification in Unicode's emoji-test.txt.  Only FULL rows are
 * offered for entry (search, shortcodes); every status is recognised in
 * text, so an emoji typed without its VS16 still counts. */
typedef enum
{
    LC_EMOJI_STATUS_FULL,
    LC_EMOJI_STATUS_MINIMAL,
    LC_EMOJI_STATUS_UNQUALIFIED,
    LC_EMOJI_STATUS_COMPONENT
} LcEmojiStatus;

/* One emoji sequence: its UTF-8 bytes, CLDR name, CLDR group, status,
 * and the gemoji aliases (space-separated, NULL when it has none). */
typedef struct
{
    const gchar  *glyph;
    const gchar  *name;
    const gchar  *group;
    LcEmojiStatus status;
    const gchar  *aliases;
} LcEmojiRow;

/* One alias (without colons) and the index of its row. */
typedef struct
{
    const gchar *code;
    guint        row;
} LcEmojiCode;

extern const LcEmojiRow  lc_emoji_rows[];
extern const guint       lc_emoji_n_rows;
extern const LcEmojiCode lc_emoji_codes[];
extern const guint       lc_emoji_n_codes;

G_END_DECLS
