/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * lc-text-split.h - One long markdown text as several messages.
 *
 * A Matrix event holds 64 KiB, and in an encrypted room a third less.
 * A longer reply used to be sent as it was and refused by the server
 * for good, so nobody read any of it.  Both Matrix channels cut it here
 * instead.
 *
 * The caller says what fits (a callback that measures the event it
 * would send), so the parts are as long as the room allows.  A cut is
 * made at the end of a paragraph, else of a line, else between two
 * words, else between two characters.  A fenced code block that is cut
 * is closed at the end of one part and opened again, with its language,
 * at the start of the next: each part is markdown of its own.
 *
 * Parts are taken one at a time, each when it is about to be sent, so a
 * room that became encrypted in between still gets parts that fit.
 *
 * Library-internal: not installed, not in the GIR.
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

#ifndef __GI_SCANNER__

typedef struct _LcTextSplitter LcTextSplitter;

/*
 * LcTextFits:
 * @part: a candidate part
 * @user_data: the caller's
 *
 * Returns: %TRUE when a message with @part as its body can be sent
 */
typedef gboolean (*LcTextFits)(const gchar *part, gpointer user_data);

/*
 * lc_text_splitter_new:
 * @text: UTF-8 markdown (copied); may be empty
 *
 * Returns: (transfer full): a splitter at the start of @text
 */
LcTextSplitter *lc_text_splitter_new(const gchar *text);

void lc_text_splitter_free(LcTextSplitter *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcTextSplitter, lc_text_splitter_free)

/*
 * lc_text_splitter_peek:
 * @self: a splitter that is not done
 * @fits: what can be sent; must accept every shorter part of a text of
 *   which it accepts a longer one
 * @user_data: for @fits
 *
 * The longest next part @fits accepts, cut at a good place.  The
 * splitter does not move: asking again with a stricter @fits gives a
 * shorter part from the same place.
 *
 * Returns: (transfer full) (nullable): the part, or %NULL when not even
 *   one character fits
 */
gchar *lc_text_splitter_peek(LcTextSplitter *self,
                             LcTextFits      fits,
                             gpointer        user_data);

/*
 * lc_text_splitter_is_last:
 *
 * Returns: %TRUE when nothing is left after the part peeked last
 */
gboolean lc_text_splitter_is_last(LcTextSplitter *self);

/*
 * lc_text_splitter_advance:
 *
 * Moves past the part peeked last: it was sent.
 */
void lc_text_splitter_advance(LcTextSplitter *self);

#endif /* __GI_SCANNER__ */

G_END_DECLS
