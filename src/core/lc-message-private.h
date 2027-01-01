/*
 * lc-message-private.h - Library-internal message helpers.
 *
 * Not installed and not part of the GIR.  lc_failure_reason_cut() is the
 * one rule for how much of a failure reaches a room: the reason that
 * lc_outbound_message_set_failure() stores, and the "Error: ..." body
 * that lc_app_error_to_user_message() builds, both use it.  Include
 * after libreclaw.h.
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_MESSAGE_PRIVATE_H
#define LC_MESSAGE_PRIVATE_H

#include <glib.h>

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

#endif /* __GI_SCANNER__ */

G_END_DECLS

#endif /* LC_MESSAGE_PRIVATE_H */
