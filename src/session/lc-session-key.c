/*
 * lc-session-key.c - Boxed type for parsed session keys
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

#include <string.h>

/* ========================================================================= */
/* LcSessionKey                                                              */
/* ========================================================================= */

struct _LcSessionKey
{
    gchar *channel;
    gchar *room;
    gchar *sender;
    gchar *thread;
    gint   ref_count;
};

G_DEFINE_BOXED_TYPE(LcSessionKey, lc_session_key,
                    lc_session_key_copy, lc_session_key_free)

/*
 * lc_session_key_new:
 * @channel: the channel identifier for this session
 * @room: (nullable): the room identifier within the channel
 * @sender: the sender identifier who initiated the session
 * @thread: (nullable): the thread identifier within the room
 *
 * Creates a new #LcSessionKey from the given components. The session
 * key uniquely identifies a conversation context by combining channel,
 * room, sender, and optional thread identifiers.
 *
 * Returns: (transfer full): a new #LcSessionKey
 */
LcSessionKey *
lc_session_key_new(
    const gchar *channel,
    const gchar *room,
    const gchar *sender,
    const gchar *thread
){
    LcSessionKey *key;

    g_return_val_if_fail(channel != NULL, NULL);
    g_return_val_if_fail(sender != NULL, NULL);

    key = g_new0(LcSessionKey, 1);
    key->channel   = g_strdup(channel);
    key->room      = g_strdup(room);
    key->sender    = g_strdup(sender);
    key->thread    = g_strdup(thread);
    key->ref_count = 1;

    return key;
}

/*
 * lc_session_key_copy:
 * @key: an #LcSessionKey
 *
 * Creates a deep copy of the given session key. All string fields
 * are duplicated so the copy is fully independent.
 *
 * Returns: (transfer full): a copy of @key
 */
LcSessionKey *
lc_session_key_copy(const LcSessionKey *key)
{
    g_return_val_if_fail(key != NULL, NULL);

    return lc_session_key_new(
        key->channel, key->room, key->sender, key->thread
    );
}

/*
 * lc_session_key_free:
 * @key: (nullable): an #LcSessionKey
 *
 * Frees the memory associated with a session key. If @key is %NULL,
 * this function does nothing.
 */
void
lc_session_key_free(LcSessionKey *key)
{
    if (key == NULL)
        return;

    g_free(key->channel);
    g_free(key->room);
    g_free(key->sender);
    g_free(key->thread);
    g_free(key);
}

/*
 * lc_session_key_get_channel:
 * @key: an #LcSessionKey
 *
 * Retrieves the channel component of the session key.
 *
 * Returns: (transfer none): the channel identifier
 */
const gchar *
lc_session_key_get_channel(const LcSessionKey *key)
{
    g_return_val_if_fail(key != NULL, NULL);
    return key->channel;
}

/*
 * lc_session_key_get_room:
 * @key: an #LcSessionKey
 *
 * Retrieves the room component of the session key.
 *
 * Returns: (transfer none) (nullable): the room identifier, or %NULL
 */
const gchar *
lc_session_key_get_room(const LcSessionKey *key)
{
    g_return_val_if_fail(key != NULL, NULL);
    return key->room;
}

/*
 * lc_session_key_get_sender:
 * @key: an #LcSessionKey
 *
 * Retrieves the sender component of the session key.
 *
 * Returns: (transfer none): the sender identifier
 */
const gchar *
lc_session_key_get_sender(const LcSessionKey *key)
{
    g_return_val_if_fail(key != NULL, NULL);
    return key->sender;
}

/*
 * lc_session_key_get_thread:
 * @key: an #LcSessionKey
 *
 * Retrieves the thread component of the session key.
 *
 * Returns: (transfer none) (nullable): the thread identifier, or %NULL
 */
const gchar *
lc_session_key_get_thread(const LcSessionKey *key)
{
    g_return_val_if_fail(key != NULL, NULL);
    return key->thread;
}

/*
 * lc_session_key_to_string:
 * @key: an #LcSessionKey
 *
 * Produces a human-readable string representation of the session key.
 * The format is "channel:room:sender" when thread is %NULL, or
 * "channel:room:sender:thread" when a thread identifier is present.
 * Suitable for use as a hash-table key or for logging purposes.
 *
 * Returns: (transfer full): a newly allocated string; free with g_free()
 */
gchar *
lc_session_key_to_string(const LcSessionKey *key)
{
    g_return_val_if_fail(key != NULL, NULL);

    if (key->thread != NULL) {
        return g_strdup_printf("%s:%s:%s:%s",
                               key->channel,
                               key->room ? key->room : "",
                               key->sender,
                               key->thread);
    }

    return g_strdup_printf("%s:%s:%s",
                           key->channel,
                           key->room ? key->room : "",
                           key->sender);
}

/*
 * lc_session_key_hash:
 * @key: an #LcSessionKey
 *
 * Computes a hash value for the session key by hashing its string
 * representation. This function is suitable for use as a #GHashFunc.
 *
 * Returns: a hash value for @key
 */
guint
lc_session_key_hash(const LcSessionKey *key)
{
    g_autofree gchar *str = NULL;

    g_return_val_if_fail(key != NULL, 0);

    str = lc_session_key_to_string(key);
    return g_str_hash(str);
}

/*
 * lc_session_key_equal:
 * @a: an #LcSessionKey
 * @b: another #LcSessionKey
 *
 * Compares two session keys for equality by comparing all four
 * component fields (channel, room, sender, thread) using g_strcmp0.
 * This function is suitable for use as a #GEqualFunc.
 *
 * Returns: %TRUE if @a and @b are equal
 */
gboolean
lc_session_key_equal(const LcSessionKey *a,
                     const LcSessionKey *b)
{
    g_return_val_if_fail(a != NULL, FALSE);
    g_return_val_if_fail(b != NULL, FALSE);

    return (g_strcmp0(a->channel, b->channel) == 0 &&
            g_strcmp0(a->room, b->room) == 0 &&
            g_strcmp0(a->sender, b->sender) == 0 &&
            g_strcmp0(a->thread, b->thread) == 0);
}

/*
 * lc_session_key_parse:
 * @string: (nullable): a key in the form `channel:room:sender`
 * @error: (nullable): return location for a #GError
 *
 * See the header.  Split on the first and the last ':' -- never on
 * every one -- because the room is the part that may hold colons of its
 * own: a clawtilla session room is `session:<agent>:<sid>`, a Matrix
 * room is `!id:server`.  The channel and the sender are names this
 * library chose and never contain one.
 *
 * Returns: (transfer full) (nullable): the key, or %NULL with @error set
 *
 * Since: 0.30.18
 */
LcSessionKey *
lc_session_key_parse(
    const gchar  *string,
    GError      **error
){
    const gchar      *first;
    const gchar      *last;
    const gchar      *p;
    gsize             length;
    g_autofree gchar *channel = NULL;
    g_autofree gchar *room = NULL;

    if (string == NULL) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                            "session key is missing");
        return NULL;
    }

    /* Bounded, and text: it is written into every row and file entry */
    length = strlen(string);
    if (length > LC_SESSION_KEY_MAX_LENGTH) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "session key is %" G_GSIZE_FORMAT " bytes; at most %d "
                    "are accepted", length, LC_SESSION_KEY_MAX_LENGTH);
        return NULL;
    }
    if (!g_utf8_validate(string, (gssize)length, NULL)) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                            "session key is not valid UTF-8");
        return NULL;
    }
    for (p = string; *p != '\0'; p++) {
        if (g_ascii_iscntrl(*p)) {
            g_set_error_literal(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                                "session key contains a control character");
            return NULL;
        }
    }

    /* channel : room : sender, the room taking every middle colon */
    first = strchr(string, ':');
    last  = strrchr(string, ':');
    if (first == NULL || first == last) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "session key '%s' is not channel:room:sender", string);
        return NULL;
    }

    if (first == string || last[1] == '\0' || last == first + 1) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "session key '%s' has an empty channel, room or sender",
                    string);
        return NULL;
    }

    channel = g_strndup(string, (gsize)(first - string));
    room    = g_strndup(first + 1, (gsize)(last - first - 1));

    return lc_session_key_new(channel, room, last + 1, NULL);
}
