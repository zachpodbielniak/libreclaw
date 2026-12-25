/*
 * lc-matrix-glib-channel.h - The Matrix channel on matrix-glib
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Built only into the libreclaw executable with MATRIX_GLIB=1 (VENTURE
 * #472).  Never part of liblc, its GIR or its installed headers: liblc
 * is what clawtilla and cmacs link, and matrix-glib brings SQLCipher,
 * which must not reach them (docs/design/sqlcipher-sqlite.org).
 */

#pragma once

#include "libreclaw.h"
#include <matrix-glib.h>

G_BEGIN_DECLS

#define LC_TYPE_MATRIX_GLIB_CHANNEL (lc_matrix_glib_channel_get_type())
G_DECLARE_FINAL_TYPE(LcMatrixGlibChannel, lc_matrix_glib_channel,
                     LC, MATRIX_GLIB_CHANNEL, GObject)

/**
 * lc_matrix_glib_channel_new:
 * @homeserver: the homeserver's base URL
 * @user_id: the account, e.g. "@bot:example.org"
 * @access_token: (nullable): the access token, or %NULL when
 *   lc_matrix_glib_channel_set_access_token_file() names a file
 * @require_mention: only messages that mention the account start a turn
 *
 * Creates the channel on the calling thread's thread-default main
 * context, which every request it makes and every callback it runs then
 * uses.  No I/O happens until lc_channel_connect_async().
 *
 * Returns: (transfer full): a new channel
 */
LcMatrixGlibChannel *
lc_matrix_glib_channel_new(
    const gchar *homeserver,
    const gchar *user_id,
    const gchar *access_token,
    gboolean     require_mention
);

void lc_matrix_glib_channel_set_rooms(LcMatrixGlibChannel *self,
                                      const gchar *const  *rooms);

/**
 * lc_matrix_glib_channel_set_accept_invites_from:
 * @self: an #LcMatrixGlibChannel
 * @entries: (nullable) (array zero-terminated=1): Matrix user ids and
 *   server names, or %NULL for none
 *
 * `channels.matrix.accept_invites_from` (VENTURE #478).  An invite whose
 * sender is listed -- the same user id, or a server name equal to the
 * sender's server part -- is joined; a knock on a room the agent may
 * invite into is answered with an invite when the knocker is listed.
 * Anything else is left pending.  Matching is exact: no wildcards,
 * suffixes or case folding.  An entry that is neither a user id nor a
 * server name is skipped with a message.  Invites and knocks left
 * pending under the old list are looked at again after the next sync.
 *
 * An invite's sender is matrix-glib's matrix_room_get_invite_sender()
 * (matrix-glib 0.22.6, the version this is built on: the last element of
 * the invite's stripped state, the invite itself).
 *
 * Since: 0.43.0
 */
void lc_matrix_glib_channel_set_accept_invites_from(
                                      LcMatrixGlibChannel *self,
                                      const gchar *const  *entries);
void lc_matrix_glib_channel_set_allowed_without_mention(
                                      LcMatrixGlibChannel *self,
                                      const gchar *const  *rooms);
void lc_matrix_glib_channel_set_bot_users(LcMatrixGlibChannel *self,
                                          const gchar *const  *user_ids);
void lc_matrix_glib_channel_set_max_bot_replies(LcMatrixGlibChannel *self,
                                                guint                max);
void lc_matrix_glib_channel_set_require_mention(LcMatrixGlibChannel *self,
                                                gboolean             require);

/**
 * lc_matrix_glib_channel_set_thread_sessions:
 * @self: an #LcMatrixGlibChannel
 * @thread_sessions: %TRUE to give each Matrix thread a session of its own
 *
 * `channels.matrix.thread_sessions`.  Off (the default), a message
 * written in a thread shares its room's session and only its answer goes
 * into the thread.  On, the message's session room is the room with the
 * thread's root appended (lc_inbound_message_set_session_room()), so each
 * thread is a conversation of its own.  No effect under
 * `routing_mode: agent`, which keys on nothing but the channel.
 *
 * Since: 0.44.0
 */
void lc_matrix_glib_channel_set_thread_sessions(LcMatrixGlibChannel *self,
                                                gboolean thread_sessions);
void lc_matrix_glib_channel_set_reply_context_limit(LcMatrixGlibChannel *self,
                                                    gsize                limit);
void lc_matrix_glib_channel_set_access_token_file(LcMatrixGlibChannel *self,
                                                  const gchar         *path);
void lc_matrix_glib_channel_set_device_id(LcMatrixGlibChannel *self,
                                          const gchar         *device_id);
void lc_matrix_glib_channel_set_http_timeout(LcMatrixGlibChannel *self,
                                             guint                seconds);
void lc_matrix_glib_channel_set_upload_deadline(LcMatrixGlibChannel *self,
                                                guint                seconds);
void lc_matrix_glib_channel_set_attachments_config(
                                      LcMatrixGlibChannel       *self,
                                      const LcAttachmentsConfig *config);

/**
 * lc_matrix_glib_channel_set_encryption:
 * @self: the channel
 * @encryption: %TRUE to read and write encrypted rooms
 *
 * With encryption the channel starts a #MatrixCryptoMachine on the
 * agent's crypto state (lc_matrix_glib_channel_set_state()) before it
 * syncs.  Without it an encrypted room is never written to (matrix-glib
 * refuses plaintext there) and its messages are not read.
 */
void lc_matrix_glib_channel_set_encryption(LcMatrixGlibChannel *self,
                                           gboolean             encryption);

/**
 * lc_matrix_glib_channel_set_crypto_policy:
 * @self: the channel
 * @policy: who receives the room keys of the bot's messages (copied)
 *
 * The default is matrix-glib's strict one: only devices the bot
 * verified.  From a configuration it is
 * lc_matrix_crypto_state_policy_from_config()
 * (`channels.matrix.encryption_share`).  A connected channel applies
 * it to its crypto machine at once.
 */
void lc_matrix_glib_channel_set_crypto_policy(
                                      LcMatrixGlibChannel      *self,
                                      const MatrixCryptoPolicy *policy);

/**
 * lc_matrix_glib_channel_set_accept_unverified:
 * @self: the channel
 * @accept: whether a message from a device nobody verified is read
 *
 * In an encrypted room a message is read only when matrix-glib
 * authenticated its sender: by default, only one decrypted with a key
 * from a verified device of the sender (%MATRIX_EVENT_VERIFICATION_VERIFIED).
 * With @accept, one from a device the sender lists that is not verified
 * (%MATRIX_EVENT_VERIFICATION_UNVERIFIED_DEVICE) is read too, but handed
 * on untrusted (lc_inbound_message_set_sender_trusted()): it is
 * answered, and passes no permission check.  Plaintext in an encrypted
 * room, a key no listed device owns and a forwarded key are dropped
 * either way.  From a configuration it is
 * `channels.matrix.encryption_accept` (`verified` | `unverified`).
 * VENTURE #589.
 */
void lc_matrix_glib_channel_set_accept_unverified(LcMatrixGlibChannel *self,
                                                  gboolean             accept);

/**
 * lc_matrix_glib_channel_set_verify_allow_plaintext:
 * @self: the channel
 * @allow: whether unauthenticated verification messages may move a flow
 *
 * matrix-glib's #MatrixCryptoMachine:verification-allow-plaintext: off
 * (the default), a verification message no Olm or Megolm session ties
 * to a device -- plaintext to-device, an unencrypted room event -- is
 * dropped, a request or a cancel excepted, so nobody but the flow's own
 * device can answer it with a key and a MAC.  Turn it on only for a
 * client that cannot encrypt its verification messages.  A connected
 * channel applies it to its machine at once.  From a configuration it is
 * `channels.matrix.encryption_verify_allow_plaintext` (VENTURE #595).
 */
void lc_matrix_glib_channel_set_verify_allow_plaintext(
                                      LcMatrixGlibChannel *self,
                                      gboolean             allow);

/**
 * lc_matrix_glib_channel_set_state:
 * @self: the channel
 * @state_dir: (nullable): where the agent's Matrix store lives
 * @agent_id: (nullable): the agent the store belongs to
 *
 * Names the per-agent crypto state (VENTURE #473): @state_dir must be
 * absolute, and the state is <state_dir>/agents/<agent_id>/matrix
 * (lc_matrix_crypto_state_open_async()).  Without it the channel keeps
 * its store in memory, and encryption is refused.
 */
void lc_matrix_glib_channel_set_state(LcMatrixGlibChannel *self,
                                      const gchar         *state_dir,
                                      const gchar         *agent_id);

const gchar *lc_matrix_glib_channel_get_homeserver(LcMatrixGlibChannel *self);
const gchar *lc_matrix_glib_channel_get_user_id(LcMatrixGlibChannel *self);

/**
 * lc_matrix_glib_channel_get_client:
 * @self: the channel
 *
 * Returns: (transfer none) (nullable): the client while connected
 */
MatrixClient *lc_matrix_glib_channel_get_client(LcMatrixGlibChannel *self);

/**
 * lc_matrix_glib_channel_resolve_mentions_in_room:
 * @self: the channel
 * @room_id: (nullable): the room the text goes to
 * @body: the text
 *
 * Returns: (transfer full) (element-type utf8): the members of @room_id
 *   @body names by display name, localpart or user id; never %NULL
 */
GPtrArray *
lc_matrix_glib_channel_resolve_mentions_in_room(
    LcMatrixGlibChannel *self,
    const gchar         *room_id,
    const gchar         *body
);

/**
 * lc_matrix_glib_channel_shutdown_async:
 * @self: the channel
 * @cancellable: (nullable): a #GCancellable
 * @callback: called once the channel is down and its store written
 * @user_data: data for @callback
 *
 * Disconnects, then waits -- on matrix-glib's store thread, never here
 * -- until every write the agent's crypto store has queued is on disk,
 * what stopping encryption saved included.  matrix-glib's store writes
 * through a detached thread, so a process that exits right after a
 * disconnect can lose its last writes; a one-shot command
 * (`libreclaw matrix-verify`, VENTURE #595) ends with this instead.
 * Without a crypto state it completes at once.
 */
void
lc_matrix_glib_channel_shutdown_async(
    LcMatrixGlibChannel *self,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
);

/**
 * lc_matrix_glib_channel_shutdown_finish:
 * @self: the channel
 * @result: the result
 * @error: return location for a #GError
 *
 * Returns: %FALSE when a store write failed
 */
gboolean
lc_matrix_glib_channel_shutdown_finish(
    LcMatrixGlibChannel *self,
    GAsyncResult        *result,
    GError             **error
);

/**
 * lc_matrix_glib_channel_new_from_config:
 * @config: the loaded configuration
 * @config_path: (nullable): the configuration file
 * @user_data: unused
 * @error: return location for a #GError
 *
 * The #LcMatrixBackendFactory the executable installs.
 *
 * Returns: (transfer full) (nullable): the channel
 */
LcChannel *
lc_matrix_glib_channel_new_from_config(
    LcConfig     *config,
    const gchar  *config_path,
    gpointer      user_data,
    GError      **error
);

/**
 * lc_matrix_glib_crypto_state_location:
 * @config: the loaded configuration
 * @config_path: (nullable): the configuration file
 * @state_dir: (out) (transfer full): the absolute state root
 * @agent_id: (out) (transfer full): the agent id
 * @error: return location for a #GError
 *
 * Where an agent's crypto state is: the root is session.persist_dir,
 * else the directory of @config_path, made absolute; the agent is
 * agent.name.  The state itself is
 * `<state_dir>/agents/<agent_id>/matrix`.  The channel and
 * `libreclaw matrix-forget` both ask here, so they never disagree.
 * Reads only the parsed configuration: no I/O.
 *
 * Returns: %TRUE with both set, %FALSE with @error set
 */
gboolean
lc_matrix_glib_crypto_state_location(
    LcConfig     *config,
    const gchar  *config_path,
    gchar       **state_dir,
    gchar       **agent_id,
    GError      **error
);

/**
 * lc_matrix_glib_register:
 *
 * Installs lc_matrix_glib_channel_new_from_config() as the matrix-glib
 * factory (lc_matrix_backend_set_factory()).  The libreclaw executable's
 * main() calls it; nothing in liblc does.
 */
void lc_matrix_glib_register(void);

/*
 * Test seam, not API: how long an event whose room key has not arrived
 * holds its room (0 restores the default, 60 s).  An http:// homeserver
 * is accepted only on loopback, which is what the mock homeserver is.
 */
void lc_matrix_glib_channel_test_set_decrypt_wait(guint ms);

/*
 * lc_matrix_glib_channel_test_set_send_retry:
 * @ms: how long after matrix-glib gave up on an event it is tried again,
 *   0 for the default (30 s)
 */
void lc_matrix_glib_channel_test_set_send_retry(guint ms);

/* Test seam: the first wait before a failed connect is tried again (0
 * restores the default, 5 s). */
void lc_matrix_glib_channel_test_set_connect_retry(guint ms);

/*
 * lc_matrix_glib_channel_test_dropped_freed:
 *
 * Test seam (VENTURE #830): how many queued inbound events, dropped by
 * a stop or by a room's queue overflowing, have been freed at once
 * rather than left to a step in flight.
 */
guint
lc_matrix_glib_channel_test_dropped_freed(void);

/*
 * Test seam, not API: called with what a Matrix tool's worker is about
 * to do ("read", "encrypt", "write", "check") at the start of that
 * worker, on the worker's thread (VENTURE #735).  A test holds it to
 * prove the main loop runs meanwhile.  %NULL removes it.
 */
void lc_matrix_glib_channel_test_set_tool_io_hook(void (*hook)(const gchar *what));

/*
 * Test seam, not API: how long a created room may take to reach the
 * client (0 restores the default, 30 s) (VENTURE #478).
 */
void lc_matrix_glib_channel_test_set_create_wait(guint ms);

/*
 * Test seam, not API: the bound on the rooms this channel created and
 * refused (0 restores the default, 4096) (VENTURE #478).
 */
void lc_matrix_glib_channel_test_set_room_map_max(guint max);

/*
 * Test seam, not API: how long a direct chat made for an outgoing
 * verification may take to reach the client encrypted (0 restores the
 * default, 30 s) (VENTURE #605).
 */
void lc_matrix_glib_channel_test_set_verify_dm_wait(guint ms);

/*
 * Test seam, not API: puts on @v the hint and cancel reason a flow that
 * @peer verified in plaintext ends with, as the channel builds them
 * (VENTURE #605: escaped once, at the boundary).
 */
void lc_matrix_glib_channel_test_refused_snapshot(const gchar    *peer,
                                                  LcVerification *v);

G_END_DECLS
