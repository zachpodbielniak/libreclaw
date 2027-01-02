/*
 * lc-message-private.h - Library-internal message helpers.
 *
 * Not installed and not part of the GIR.  lc_failure_reason_cut() is the
 * one rule for how long a reason is that somebody else wrote: the one that
 * lc_outbound_message_set_failure() stores, and the model guardian's.
 * Include after libreclaw.h.
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_MESSAGE_PRIVATE_H
#define LC_MESSAGE_PRIVATE_H

#include <glib.h>

#include "core/lc-message.h"

G_BEGIN_DECLS

#ifndef __GI_SCANNER__

/*
 * LC_FAILURE_REASON_MAX_CHARS:
 *
 * The most of a failure that reaches a room, in characters.
 */
#define LC_FAILURE_REASON_MAX_CHARS (300)

/*
 * lc_failure_reason_cut:
 * @text: (nullable): a failure as given, e.g. a GError message
 *
 * The first line of @text, at most LC_FAILURE_REASON_MAX_CHARS
 * characters, cut on a UTF-8 character boundary (and at the first
 * invalid byte, if any).  A CLI error can carry its stderr after the
 * first line -- ai-glib appends "(exit N; stderr: ...)", up to 4 KiB --
 * which belongs in the log, never in a room.
 *
 * Returns: (transfer full) (nullable): the cut text, %NULL for %NULL
 */
gchar *lc_failure_reason_cut(const gchar *text);

/*
 * lc_clean_label:
 * @text: (nullable): a name somebody else has chosen
 *
 * @text as it is written into a prompt beside a message: a person's or a
 * file's name, an address, a room, a MIME type.  Brackets, of which that
 * part of the prompt is made, line breaks and every other character that
 * only controls how text is shown become '_'.  The two that join letters
 * and emoji stay (U+200C, U+200D).
 *
 * Returns: (transfer full) (nullable): valid UTF-8 on one line, or %NULL
 */
gchar *lc_clean_label(const gchar *text);

/*
 * lc_path_is_one_line:
 * @path: a path
 *
 * Returns: whether @path can be written into a prompt as it is: it holds
 *   nothing lc_clean_label() would change but brackets
 */
gboolean lc_path_is_one_line(const gchar *path);

/* What the model is told of an attachment: its name, and its type.  An empty
 * one is none, for a rule looks for a line with something in it. */
gchar *lc_attachment_dup_label(const LcAttachment *attachment);
gchar *lc_attachment_dup_type_label(const LcAttachment *attachment);

/*
 * lc_attachment_is_told:
 *
 * Returns: whether the model is told of it at all: there is a file
 */
gboolean lc_attachment_is_told(const LcAttachment *attachment);

/*
 * lc_inbound_message_set_tracked_id:
 * @msg: an inbound message
 * @id: (nullable): the tracker's id for this message
 *
 * The id travels with the copy the session queues, so the turn worker
 * can record that the turn reached the CLI before the text is given to it.
 */
void lc_inbound_message_set_tracked_id(LcInboundMessage *msg,
                                       const gchar *id);

/*
 * lc_inbound_message_get_tracked_id:
 * @msg: (nullable): an inbound message
 *
 * Returns: (nullable): the tracker id, or %NULL
 */
const gchar *lc_inbound_message_get_tracked_id(const LcInboundMessage *msg);

/*
 * LcMessageHold:
 *
 * Says that a message is somewhere in this agent: whoever made it hears
 * once, when the last of them is gone.  A message carries one through
 * every copy and every rewrite of its body, so it ends with the message,
 * whichever of the many ways out the message takes -- answered, refused,
 * a command, blocked by a filter, dropped by a full queue -- and no way
 * out has to remember to say so (VENTURE #1125).
 */
typedef struct _LcMessageHold LcMessageHold;

/*
 * lc_message_hold_new:
 * @id: a name for the message, this agent's own
 * @released: called once, on the thread-default main context of this call
 * @data: (transfer full): for @released, which frees it
 *
 * Returns: (transfer full): the hold
 */
LcMessageHold *lc_message_hold_new(const gchar    *id,
                                   GDestroyNotify  released,
                                   gpointer        data);

LcMessageHold *lc_message_hold_ref(LcMessageHold *hold);

/*
 * lc_message_hold_unref:
 * @hold: (transfer full): the hold
 *
 * From any thread: a turn's worker has its own copy of the message, and
 * may be the last to let go of it.
 */
void lc_message_hold_unref(LcMessageHold *hold);

const gchar *lc_message_hold_get_id(const LcMessageHold *hold);

/* @hold is referenced, and a copy of @msg references it too. */
void lc_inbound_message_set_hold(LcInboundMessage *msg, LcMessageHold *hold);

/* Returns: (transfer none) (nullable): what @msg carries */
LcMessageHold *lc_inbound_message_get_hold(const LcInboundMessage *msg);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcMessageHold, lc_message_hold_unref)

/*
 * lc_outbound_message_take_html:
 * @html: (transfer full) (nullable): the body as HTML
 *
 * lc_outbound_message_set_body() for the HTML alone, which may be many
 * megabytes: nothing is copied, and the body stays.
 */
void lc_outbound_message_take_html(LcOutboundMessage *msg, gchar *html);

#endif /* __GI_SCANNER__ */

G_END_DECLS

#endif /* LC_MESSAGE_PRIVATE_H */
