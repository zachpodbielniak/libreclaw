/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * lc-emoji.h - One emoji table for detection, :shortcode: lookup and
 * autocomplete.
 *
 * The table is generated (tools/gen-emoji-table.sh) from Unicode's
 * emoji-test.txt and GitHub's gemoji aliases; see
 * data/emoji/PROVENANCE.org for versions and licences.  Everything that
 * needs to know what an emoji is -- the emoji-only reply rule, a
 * reaction's key, a client's ":jo" completion -- asks here, so they all
 * agree.
 */

#pragma once

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * LC_EMOJI_REACTION_MAX:
 *
 * The most emoji a reply may hold and still be a reaction: a reply of
 * one to this many emoji, and nothing else, is shown as a reaction where
 * the channel has them.
 *
 * Since: 0.32.0
 */
#define LC_EMOJI_REACTION_MAX (3)

/**
 * LcEmojiInfo:
 *
 * One emoji of the table.  It is static data: never freed, valid for the
 * life of the process.  Read it with the lc_emoji_info_get_*() accessors.
 *
 * Since: 0.32.0
 */
typedef struct _LcEmojiInfo LcEmojiInfo;

#define LC_TYPE_EMOJI_INFO (lc_emoji_info_get_type())

GType
lc_emoji_info_get_type(void) G_GNUC_CONST;

const gchar *
lc_emoji_info_get_glyph(const LcEmojiInfo *info);

const gchar *
lc_emoji_info_get_name(const LcEmojiInfo *info);

const gchar *
lc_emoji_info_get_group(const LcEmojiInfo *info);

gchar *
lc_emoji_info_dup_shortcode(const LcEmojiInfo *info);

gchar **
lc_emoji_info_dup_aliases(const LcEmojiInfo *info);

guint
lc_emoji_count(const gchar *text);

gboolean
lc_emoji_is_reaction(const gchar *text);

gchar **
lc_emoji_split_reaction(const gchar *text);

gchar *
lc_emoji_reaction_key(const gchar *text);

const LcEmojiInfo *
lc_emoji_lookup(const gchar *glyph);

const LcEmojiInfo *
lc_emoji_lookup_shortcode(const gchar *code);

GPtrArray *
lc_emoji_search(
    const gchar *query,
    guint        max
);

gchar *
lc_emoji_expand_shortcodes(const gchar *text);

gchar *
lc_emoji_describe(const gchar *glyphs);

G_END_DECLS
