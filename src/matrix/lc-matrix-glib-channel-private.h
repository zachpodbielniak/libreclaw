/*
 * lc-matrix-glib-channel-private.h - What lc-matrix-glib-tools.c needs
 *                                    of the channel's own state
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Not installed, not in the GIR.  The Matrix tools (VENTURE #735) live in
 * a file of their own so the channel's 8000 lines do not grow by another
 * subsystem; these are the few things they must ask the channel rather
 * than decide again -- whether an event's sender is who it claims (one
 * verdict, event_trust(), for what the agent is handed and what it
 * reads back), and the message map reactions are reported from.
 */

#pragma once

#include "matrix/lc-matrix-glib-channel.h"

G_BEGIN_DECLS

/*
 * lc_matrix_glib_channel_tools_iface_init:
 *
 * Fills in #LcMatrixToolsInterface for the channel
 * (lc-matrix-glib-tools.c).
 */
void
lc_matrix_glib_channel_tools_iface_init(LcMatrixToolsInterface *iface);

/*
 * lc_matrix_glib_channel_event_verified:
 *
 * Whether @event (as received, not the decrypted copy) comes from who
 * it claims, by the channel's own verdict: in a plain room any event;
 * in an encrypted room one decrypted with a key from a device the
 * channel trusts.  No I/O.
 */
gboolean
lc_matrix_glib_channel_event_verified(
    LcMatrixGlibChannel *self,
    MatrixRoom          *room,
    MatrixEvent         *event
);

/*
 * lc_matrix_glib_channel_event_readable:
 *
 * The event a reader sees: the decrypted one, or @event itself; NULL
 * for an encrypted event that has not decrypted.  Transfer none.
 */
MatrixEvent *
lc_matrix_glib_channel_event_readable(MatrixEvent *event);

/*
 * lc_matrix_glib_channel_remember_sent:
 *
 * Remembers a message the agent sent, so a reaction to it is reported
 * as one to the agent's own message, as for a reply.
 */
void
lc_matrix_glib_channel_remember_sent(
    LcMatrixGlibChannel *self,
    const gchar         *event_id,
    const gchar         *body
);

/*
 * lc_matrix_glib_channel_room_says_direct:
 *
 * Whether @own_user_id's own m.room.member in @room marks the room a
 * direct chat (VENTURE #738): `is_direct` on an invite, or on the
 * invite a join replaced (`unsigned.prev_content`).  No I/O.
 */
gboolean
lc_matrix_glib_channel_room_says_direct(
    MatrixRoom  *room,
    const gchar *own_user_id
);

G_END_DECLS
