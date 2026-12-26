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

#include "channel/lc-call-carrier.h"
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

/*
 * lc_matrix_tools_existing_dm:
 *
 * The joined direct chat with @user_id, an encrypted one before a plain
 * one; NULL when there is none.  Transfer none; no I/O.
 */
MatrixRoom *
lc_matrix_tools_existing_dm(
    MatrixClient *client,
    const gchar  *user_id
);

/* The machine that holds the agent's keys; NULL without encryption. */
MatrixCryptoMachine *
lc_matrix_glib_channel_get_machine(LcMatrixGlibChannel *self);

/*
 * lc_matrix_glib_channel_may_speak:
 *
 * Whether what @user_id says aloud in @room may reach the agent: the
 * same rule as for what they write there (channels.matrix.rooms, a room
 * the agent created), except that `bot_users` are never heard: nothing
 * counts two agents' turns in a call.
 */
gboolean
lc_matrix_glib_channel_may_speak(
    LcMatrixGlibChannel *self,
    MatrixRoom          *room,
    const gchar         *user_id
);

/*
 * lc_matrix_glib_channel_carrier_iface_init:
 *
 * Fills in #LcCallCarrierInterface for the channel
 * (lc-matrix-glib-calls.c).
 */
void
lc_matrix_glib_channel_carrier_iface_init(LcCallCarrierInterface *iface);

/*
 * lc_matrix_glib_channel_call_event:
 * @event: a call notification, decrypted, from a sender who may command
 *   the agent in @room
 * @named: whether it names the agent, and not only the whole room
 * @trusted: whether the sender is known to be who the event says
 *
 * Reports a ring that is for the agent.
 */
void
lc_matrix_glib_channel_call_event(
    LcMatrixGlibChannel *self,
    MatrixRoom          *room,
    MatrixEvent         *event,
    gboolean             named,
    gboolean             trusted
);

/*
 * lc_matrix_tools_encrypt_async:
 * @data: an attachment's plaintext (referenced)
 * @callback: called on the caller's thread-default context
 * @user_data: for @callback
 *
 * Encrypts @data as an encrypted-room attachment on a worker thread --
 * the Matrix tools' worker_encrypt(), shared with the channel's reply
 * path (VENTURE #812), whose matrix_media_manager_upload_encrypted_async()
 * ran AES and SHA-256 over the whole file on the main loop.
 */
void
lc_matrix_tools_encrypt_async(
    GBytes              *data,
    GAsyncReadyCallback  callback,
    gpointer             user_data
);

/*
 * lc_matrix_tools_encrypt_finish:
 * @file: (out) (transfer full): the attachment's key and hashes, its URL
 *   still to be set once the ciphertext is uploaded
 * @wire: (out) (transfer full): the ciphertext to upload
 *
 * Returns: %TRUE on success
 */
gboolean
lc_matrix_tools_encrypt_finish(
    GAsyncResult         *result,
    MatrixEncryptedFile **file,
    GBytes              **wire,
    GError              **error
);

G_END_DECLS
