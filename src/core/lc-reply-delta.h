/*
 * lc-reply-delta.h - A piece of a reply that is still being written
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

/**
 * LcReplyDeltaKind:
 * @LC_REPLY_DELTA_TEXT: the next words of a block
 * @LC_REPLY_DELTA_TOOL: a tool started; the text is its name
 * @LC_REPLY_DELTA_TOOL_END: a tool finished; the text is its name, when
 *   the backend says it
 * @LC_REPLY_DELTA_RETRACT: the text of the block it names, and of every
 *   block sent after that one, is no longer part of the reply
 *
 * What one piece of a running reply is.
 *
 * Since: 0.49.0
 */
typedef enum {
    LC_REPLY_DELTA_TEXT,
    LC_REPLY_DELTA_TOOL,
    LC_REPLY_DELTA_TOOL_END,
    LC_REPLY_DELTA_RETRACT
} LcReplyDeltaKind;

/**
 * LcReplyDelta:
 *
 * A piece of the reply a turn is writing, sent only for a message that
 * asked for it (lc_inbound_message_set_deltas()).  It is what a voice
 * call speaks before the turn is over.
 *
 * A block is what the model wrote between two tool calls.  The blocks
 * that were not retracted, in order, are the text of the reply message.
 * That message is still sent, and it is the one that counts: a hook may
 * have added to it.
 *
 * Unlike an #LcTurnStep, which leaves out the closing text because the
 * reply carries it, this is that text.
 *
 * Since: 0.49.0
 */
typedef struct _LcReplyDelta LcReplyDelta;

#define LC_TYPE_REPLY_DELTA (lc_reply_delta_get_type())

GType              lc_reply_delta_get_type       (void) G_GNUC_CONST;

/**
 * lc_reply_delta_new:
 * @kind: what the piece is
 * @seq: its place in the turn, counting from 1
 * @block: the block it is about, counting from 1, or 0
 * @text: (nullable): the words, or the tool's name
 *
 * Returns: (transfer full): a new #LcReplyDelta
 *
 * Since: 0.49.0
 */
LcReplyDelta *     lc_reply_delta_new            (LcReplyDeltaKind  kind,
                                                  guint             seq,
                                                  guint             block,
                                                  const gchar      *text);

/**
 * lc_reply_delta_copy:
 * @self: an #LcReplyDelta
 *
 * Returns: (transfer full): a copy of @self
 *
 * Since: 0.49.0
 */
LcReplyDelta *     lc_reply_delta_copy           (const LcReplyDelta *self);

/**
 * lc_reply_delta_free:
 * @self: (transfer full) (nullable): an #LcReplyDelta
 *
 * Since: 0.49.0
 */
void               lc_reply_delta_free           (LcReplyDelta *self);

/**
 * lc_reply_delta_append:
 * @self: an #LcReplyDelta
 * @text: more words of the same block
 *
 * Joins @text to a piece that has not been sent yet.
 *
 * Since: 0.49.0
 */
void               lc_reply_delta_append         (LcReplyDelta *self,
                                                  const gchar  *text);

/**
 * lc_reply_delta_get_kind:
 * @self: an #LcReplyDelta
 *
 * Returns: what the piece is
 *
 * Since: 0.49.0
 */
LcReplyDeltaKind   lc_reply_delta_get_kind       (const LcReplyDelta *self);

/**
 * lc_reply_delta_get_seq:
 * @self: an #LcReplyDelta
 *
 * Returns: its place in the turn, counting from 1 with no gaps
 *
 * Since: 0.49.0
 */
guint              lc_reply_delta_get_seq        (const LcReplyDelta *self);

/**
 * lc_reply_delta_get_block:
 * @self: an #LcReplyDelta
 *
 * Returns: the block it is about, counting from 1; 0 for a tool
 *
 * Since: 0.49.0
 */
guint              lc_reply_delta_get_block      (const LcReplyDelta *self);

/**
 * lc_reply_delta_get_text:
 * @self: an #LcReplyDelta
 *
 * Returns: (transfer none) (nullable): the words, or the tool's name
 *
 * Since: 0.49.0
 */
const gchar *      lc_reply_delta_get_text       (const LcReplyDelta *self);

/**
 * lc_reply_delta_kind_to_string:
 * @kind: a kind
 *
 * Returns: (transfer none): its name on the wire: "text", "tool",
 *   "tool_end" or "retract"
 *
 * Since: 0.49.0
 */
const gchar *      lc_reply_delta_kind_to_string (LcReplyDeltaKind kind);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcReplyDelta, lc_reply_delta_free)

G_END_DECLS
