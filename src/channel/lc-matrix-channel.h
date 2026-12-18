/*
 * lc-matrix-channel.h - Matrix messaging channel via libsoup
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

#include "lc-types.h"
#include "channel/lc-channel.h"

G_BEGIN_DECLS

#define LC_TYPE_MATRIX_CHANNEL (lc_matrix_channel_get_type())
G_DECLARE_FINAL_TYPE(LcMatrixChannel, lc_matrix_channel, LC, MATRIX_CHANNEL, GObject)

/**
 * lc_matrix_channel_new:
 * @homeserver: the Matrix homeserver URL (e.g. "https://matrix.example.com")
 * @user_id: the fully qualified Matrix user ID (e.g. "@bot:example.com")
 * @access_token: the access token for authenticating with the homeserver
 * @require_mention: whether to ignore messages that do not mention the bot
 *
 * Creates a new #LcMatrixChannel that implements the #LcChannel interface.
 * The channel uses libsoup to communicate with the Matrix client-server
 * API, performing long-poll /sync requests to receive messages and
 * sending responses via the /send endpoint.
 *
 * Returns: (transfer full): a new #LcMatrixChannel
 */
LcMatrixChannel *
lc_matrix_channel_new(
    const gchar *homeserver,
    const gchar *user_id,
    const gchar *access_token,
    gboolean     require_mention
);

/**
 * lc_matrix_channel_new_from_config:
 * @config: the loaded configuration
 * @config_path: (nullable): the configuration file; the sync token is
 *   kept in `matrix-sync-token` beside it
 * @error: return location for a #GError
 *
 * Builds the channel from `channels.matrix`, as LcApp does through
 * lc_matrix_backend_create().  No I/O.
 *
 * Returns: (transfer full) (nullable): the channel, or %NULL with @error
 *   set when homeserver or user_id is missing
 *
 * Since: 0.41.0
 */
LcChannel *
lc_matrix_channel_new_from_config(
    LcConfig     *config,
    const gchar  *config_path,
    GError      **error
);

/**
 * lc_matrix_channel_set_rooms:
 * @self: an #LcMatrixChannel
 * @rooms: (array zero-terminated=1): a %NULL-terminated array of room
 *   identifiers to listen on (e.g. "!abc:example.com")
 *
 * Sets the list of Matrix rooms this channel should monitor. Only
 * messages from these rooms will be processed. If no rooms are set,
 * the channel listens on all joined rooms.
 */
void
lc_matrix_channel_set_rooms(
    LcMatrixChannel   *self,
    const gchar *const *rooms
);

/**
 * lc_matrix_channel_set_allowed_without_mention:
 * @self: an #LcMatrixChannel
 * @rooms: (array zero-terminated=1): a %NULL-terminated array of room
 *   identifiers that bypass the require_mention filter
 *
 * Sets the list of rooms where messages are always processed
 * regardless of whether they mention the bot. Useful for DM rooms.
 */
void
lc_matrix_channel_set_allowed_without_mention(
    LcMatrixChannel    *self,
    const gchar *const *rooms
);

/**
 * lc_matrix_channel_set_bot_users:
 * @self: an #LcMatrixChannel
 * @user_ids: (array zero-terminated=1) (nullable): a %NULL-terminated
 *   array of Matrix user ids that are bots, or %NULL for none
 *
 * Names the other automated accounts this one shares rooms with
 * (`channels.matrix.bot_users`).  Their messages are answered like
 * anybody's, but only so many in a row: see
 * lc_matrix_channel_set_max_bot_replies().
 *
 * Since: 0.30.3
 */
void
lc_matrix_channel_set_bot_users(
    LcMatrixChannel    *self,
    const gchar *const *user_ids
);

/**
 * lc_matrix_channel_set_max_bot_replies:
 * @self: an #LcMatrixChannel
 * @max_bot_replies: how many messages from `bot_users` a room answers
 *   in a row, or 0 for no limit
 *
 * Two bots in one room answer each other until something stops them.
 * A room answers at most this many messages from the accounts in
 * `bot_users` in a row; anybody else writing in the room starts the
 * count again.  The default is 3 (`channels.matrix.max_bot_replies`).
 *
 * Since: 0.30.3
 */
void
lc_matrix_channel_set_max_bot_replies(
    LcMatrixChannel *self,
    guint            max_bot_replies
);

/**
 * lc_matrix_channel_process_timeline:
 * @self: an #LcMatrixChannel
 * @room_id: the room the events are from
 * @events: a JSON array of Matrix timeline events
 *
 * Runs one room's timeline events through the inbound filters --
 * own messages, notices, empty bodies, bots past their allowance,
 * mentions -- and emits #LcChannel::message-received for each one that
 * passes, exactly as the sync loop does.  For tests, which otherwise
 * need a homeserver to reach any of it.
 *
 * A message is emitted before this returns unless it has to wait: a
 * reply whose replied-to event is being fetched (only while the channel
 * is connected), or anything after one in the same room.  Those are
 * emitted, in the room's order, once the fetch finishes.
 *
 * Since: 0.30.3
 */
void
lc_matrix_channel_process_timeline(
    LcMatrixChannel *self,
    const gchar     *room_id,
    JsonArray       *events
);

/**
 * lc_matrix_channel_set_require_mention:
 * @self: an #LcMatrixChannel
 * @require_mention: %TRUE to only process messages that mention the bot
 *
 * Updates the require_mention filter at runtime. When %TRUE, only messages
 * that @-mention the bot's user ID are processed; rooms listed in
 * allowed_without_mention are always processed regardless of this setting.
 */
void
lc_matrix_channel_set_require_mention(
    LcMatrixChannel *self,
    gboolean         require_mention
);

/**
 * lc_matrix_channel_set_access_token_file:
 * @self: an #LcMatrixChannel
 * @path: filesystem path to a file containing the access token
 *
 * Sets a file path from which the access token is read at connect
 * time. This is an alternative to passing the token directly in
 * lc_matrix_channel_new(), useful for credential rotation without
 * restarting the application.
 */
void
lc_matrix_channel_set_access_token_file(
    LcMatrixChannel *self,
    const gchar     *path
);

/**
 * lc_matrix_channel_set_sync_token_file:
 * @self: an #LcMatrixChannel
 * @path: filesystem path where the sync pagination token is persisted
 *
 * Sets the file path used to persist the Matrix /sync pagination
 * token across restarts. When set, the token is saved after each
 * successful sync and restored on the next connect, preventing
 * replay of already-processed messages.
 */
void
lc_matrix_channel_set_sync_token_file(
    LcMatrixChannel *self,
    const gchar     *path
);

/**
 * lc_matrix_channel_set_reply_context_limit:
 * @self: an #LcMatrixChannel
 * @limit: maximum number of characters to include from the original
 *   message body when constructing reply context. Use 0 for unlimited.
 *
 * Sets the truncation limit for reply context bodies.
 */
void
lc_matrix_channel_set_reply_context_limit(
    LcMatrixChannel *self,
    gsize            limit
);

/**
 * lc_matrix_channel_set_http_timeout:
 * @self: an #LcMatrixChannel
 * @timeout_seconds: io-inactivity timeout in seconds (0 disables)
 *
 * Sets the io-inactivity timeout applied to every Matrix HTTP
 * request.  Must exceed the 30 s /sync long-poll hold.  Takes effect
 * on the next (re)connect.  Default: 60.
 *
 * Since: 0.23.3
 */
void
lc_matrix_channel_set_http_timeout(
    LcMatrixChannel *self,
    guint            timeout_seconds
);

/**
 * lc_matrix_channel_set_upload_deadline:
 * @self: an #LcMatrixChannel
 * @deadline_seconds: wall-clock bound on one outbound media upload,
 *   or 0 to disable
 *
 * Bounds how long an outbound attachment upload may take in total.
 * This is deliberately not the same thing as the io-inactivity timeout
 * set by lc_matrix_channel_set_http_timeout(): a peer that dribbles a
 * byte every few seconds resets an inactivity timer forever, but it
 * cannot outrun a wall-clock deadline.
 *
 * Since: 0.25.15
 */
void
lc_matrix_channel_set_upload_deadline(
    LcMatrixChannel *self,
    guint            deadline_seconds
);

/**
 * lc_matrix_channel_set_attachments_config:
 * @self: an #LcMatrixChannel
 * @config: (nullable): the configuration, or %NULL to disable downloading
 *
 * Installs a deep copy of the attachments configuration.  When set and
 * enabled, media events have their mxc:// contents downloaded to the
 * configured tmpdir so the session pipeline can reference the local
 * path from the AI prompt.  Passing %NULL disables downloading.
 */
void
lc_matrix_channel_set_attachments_config(
    LcMatrixChannel           *self,
    const LcAttachmentsConfig *config
);

/**
 * lc_matrix_channel_get_homeserver:
 * @self: an #LcMatrixChannel
 *
 * Retrieves the Matrix homeserver URL configured for this channel.
 *
 * Returns: (transfer none): the homeserver URL
 */
const gchar *
lc_matrix_channel_get_homeserver(LcMatrixChannel *self);

/**
 * lc_matrix_channel_get_user_id:
 * @self: an #LcMatrixChannel
 *
 * Retrieves the Matrix user ID configured for this channel.
 *
 * Returns: (transfer none): the fully qualified Matrix user ID
 */
const gchar *
lc_matrix_channel_get_user_id(LcMatrixChannel *self);

/**
 * lc_matrix_channel_resolve_mentions:
 * @self: an #LcMatrixChannel
 * @body: the message body to scan for @name mentions
 *
 * Room-blind scan. Display names belong to one room, so this returns
 * an empty array. Prefer
 * lc_matrix_channel_resolve_mentions_in_room(). A %NULL @body is a
 * caller error.
 *
 * Returns: (transfer full) (element-type utf8): a #GPtrArray of
 *   matched Matrix user ID strings. May be empty but never %NULL.
 */
GPtrArray *
lc_matrix_channel_resolve_mentions(
    LcMatrixChannel *self,
    const gchar     *body
);

/**
 * lc_matrix_channel_resolve_mentions_in_room:
 * @self: an #LcMatrixChannel
 * @room_id: (nullable): the room the reply is going to
 * @body: the message body to scan
 *
 * Resolves @display-name, @localpart and full MXID mentions against
 * the members of @room_id. Matching is case-insensitive and stops at
 * a non-alphanumeric boundary. A %NULL or empty @room_id returns an
 * empty array.
 *
 * Returns: (transfer full) (element-type utf8): matched user ids.
 *   May be empty but never %NULL when @self and @body are valid.
 */
GPtrArray *
lc_matrix_channel_resolve_mentions_in_room(
    LcMatrixChannel *self,
    const gchar     *room_id,
    const gchar     *body
);

G_END_DECLS
