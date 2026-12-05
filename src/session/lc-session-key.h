/*
 * lc-session-key.h - Boxed type for parsed session keys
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

#define LC_TYPE_SESSION_KEY (lc_session_key_get_type())

GType lc_session_key_get_type(void) G_GNUC_CONST;

/**
 * lc_session_key_new:
 * @channel: the channel identifier for this session
 * @room: (nullable): the room identifier within the channel
 * @sender: the sender identifier who initiated the session
 * @thread: (nullable): the thread identifier within the room
 *
 * Creates a new #LcSessionKey from the given components. The session
 * key uniquely identifies a conversation context by combining channel,
 * room, sender, and thread identifiers.
 *
 * Returns: (transfer full): a new #LcSessionKey
 */
LcSessionKey *
lc_session_key_new(
    const gchar *channel,
    const gchar *room,
    const gchar *sender,
    const gchar *thread
);

/**
 * lc_session_key_copy:
 * @key: an #LcSessionKey
 *
 * Creates a deep copy of the given session key.
 *
 * Returns: (transfer full): a copy of @key
 */
LcSessionKey * lc_session_key_copy(const LcSessionKey *key);

/**
 * lc_session_key_free:
 * @key: (nullable): an #LcSessionKey
 *
 * Frees the memory associated with a session key. If @key is %NULL,
 * this function does nothing.
 */
void           lc_session_key_free(LcSessionKey *key);

/**
 * lc_session_key_get_channel:
 * @key: an #LcSessionKey
 *
 * Retrieves the channel component of the session key.
 *
 * Returns: (transfer none): the channel identifier
 */
const gchar *  lc_session_key_get_channel(const LcSessionKey *key);

/**
 * lc_session_key_get_room:
 * @key: an #LcSessionKey
 *
 * Retrieves the room component of the session key.
 *
 * Returns: (transfer none) (nullable): the room identifier, or %NULL
 */
const gchar *  lc_session_key_get_room(const LcSessionKey *key);

/**
 * lc_session_key_get_sender:
 * @key: an #LcSessionKey
 *
 * Retrieves the sender component of the session key.
 *
 * Returns: (transfer none): the sender identifier
 */
const gchar *  lc_session_key_get_sender(const LcSessionKey *key);

/**
 * lc_session_key_get_thread:
 * @key: an #LcSessionKey
 *
 * Retrieves the thread component of the session key.
 *
 * Returns: (transfer none) (nullable): the thread identifier, or %NULL
 */
const gchar *  lc_session_key_get_thread(const LcSessionKey *key);

/**
 * lc_session_key_to_string:
 * @key: an #LcSessionKey
 *
 * Produces a human-readable string representation of the session key,
 * suitable for use as a hash-table key or for logging purposes.
 *
 * Returns: (transfer full): a newly allocated string
 */
gchar *        lc_session_key_to_string(const LcSessionKey *key);

/**
 * lc_session_key_hash:
 * @key: an #LcSessionKey
 *
 * Computes a hash value for the session key. This function is suitable
 * for use as a #GHashFunc.
 *
 * Returns: a hash value for @key
 */
guint          lc_session_key_hash(const LcSessionKey *key);

/**
 * lc_session_key_equal:
 * @a: an #LcSessionKey
 * @b: another #LcSessionKey
 *
 * Compares two session keys for equality. This function is suitable
 * for use as a #GEqualFunc.
 *
 * Returns: %TRUE if @a and @b are equal
 */
gboolean       lc_session_key_equal(const LcSessionKey *a,
                                    const LcSessionKey *b);

/**
 * LC_SESSION_KEY_MAX_LENGTH:
 *
 * The longest string lc_session_key_parse() accepts, in bytes.  A key
 * is stored in every session row and file entry, so one that arrived
 * on the wire is bounded.
 *
 * Since: 0.30.18
 */
#define LC_SESSION_KEY_MAX_LENGTH (1024)

/**
 * lc_session_key_parse:
 * @string: (nullable): a key in the form `channel:room:sender`
 * @error: (nullable): return location for a #GError
 *
 * Parses the string form lc_session_key_to_string() writes for a key
 * with no thread.  The channel is everything before the first ':', the
 * sender everything after the last one, and the room everything in
 * between, so a room may itself contain ':' (`session:chief:01abc`, a
 * Matrix `!id:server`).  A thread cannot be told apart from a room
 * written that way, so the parsed key never has one, and
 * lc_session_key_to_string() of the result is @string again.
 *
 * Refused, with %LC_ERROR_CONFIG_INVALID: %NULL, a string longer than
 * %LC_SESSION_KEY_MAX_LENGTH, invalid UTF-8, a control character, fewer
 * than two ':', or an empty channel, room or sender.
 *
 * Returns: (transfer full) (nullable): the key, or %NULL with @error set
 *
 * Since: 0.30.18
 */
LcSessionKey * lc_session_key_parse(const gchar  *string,
                                    GError      **error);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcSessionKey, lc_session_key_free)

G_END_DECLS
