/*
 * lc-message-tracker.h - In-flight message tracking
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

#define LC_TYPE_MESSAGE_TRACKER (lc_message_tracker_get_type())
G_DECLARE_FINAL_TYPE(LcMessageTracker, lc_message_tracker, LC, MESSAGE_TRACKER, GObject)

/**
 * LcTrackedMessage:
 *
 * Metadata for a single in-flight message being processed by the
 * AI backend. Persisted to disk so that messages can be resumed
 * after a restart.
 */
typedef struct _LcTrackedMessage LcTrackedMessage;

/**
 * lc_message_tracker_new:
 * @persist_dir: (nullable): directory for messages.yaml persistence
 *
 * Creates a new message tracker.
 *
 * Returns: (transfer full): a new #LcMessageTracker
 */
LcMessageTracker *
lc_message_tracker_new(const gchar *persist_dir);

/**
 * lc_message_tracker_add:
 * @self: an #LcMessageTracker
 * @session_key: the session key processing this message
 * @ai_session_id: (nullable): the Claude session UUID
 * @channel: the origin channel name
 * @room: (nullable): the origin room ID
 * @sender: the sender user ID
 * @body: the full message body (preview is extracted automatically)
 *
 * Registers a new in-flight message and persists the tracker state.
 *
 * Returns: (transfer none): the auto-generated message ID
 */
const gchar *
lc_message_tracker_add(
    LcMessageTracker *self,
    const gchar      *session_key,
    const gchar      *ai_session_id,
    const gchar      *channel,
    const gchar      *room,
    const gchar      *sender,
    const gchar      *body
);

/**
 * lc_message_tracker_remove:
 * @self: an #LcMessageTracker
 * @message_id: the message ID to remove
 *
 * Removes a tracked message (completed or cancelled) and saves.
 *
 * Returns: %TRUE if found and removed
 */
gboolean
lc_message_tracker_remove(
    LcMessageTracker *self,
    const gchar      *message_id
);

/**
 * lc_message_tracker_get_count:
 * @self: an #LcMessageTracker
 *
 * Returns the number of in-flight messages.
 *
 * Returns: the count
 */
guint
lc_message_tracker_get_count(LcMessageTracker *self);

/**
 * lc_message_tracker_format:
 * @self: an #LcMessageTracker
 *
 * Builds a human-readable listing of all in-flight messages.
 *
 * Returns: (transfer full): a formatted string. Free with g_free().
 */
gchar *
lc_message_tracker_format(LcMessageTracker *self);

/**
 * lc_message_tracker_save:
 * @self: an #LcMessageTracker
 * @error: (nullable): return location for a #GError
 *
 * Persists the tracker state to messages.yaml.
 *
 * Returns: %TRUE on success
 */
gboolean
lc_message_tracker_save(
    LcMessageTracker *self,
    GError          **error
);

/**
 * lc_message_tracker_load:
 * @self: an #LcMessageTracker
 * @error: (nullable): return location for a #GError
 *
 * Loads tracker state from messages.yaml.
 *
 * Returns: %TRUE on success
 */
gboolean
lc_message_tracker_load(
    LcMessageTracker *self,
    GError          **error
);

/**
 * lc_message_tracker_set_database:
 * @self: an #LcMessageTracker
 * @db: (nullable): an #LcDatabase for persistence, or %NULL
 *
 * Sets the database backend. When set, save/load use the DB
 * instead of YAML.
 */
void
lc_message_tracker_set_database(
    LcMessageTracker *self,
    LcDatabase       *db
);

/* ---- Tracked message accessors ---- */

const gchar * lc_tracked_message_get_id(const LcTrackedMessage *msg);
const gchar * lc_tracked_message_get_session_key(const LcTrackedMessage *msg);
const gchar * lc_tracked_message_get_ai_session_id(const LcTrackedMessage *msg);
const gchar * lc_tracked_message_get_channel(const LcTrackedMessage *msg);
const gchar * lc_tracked_message_get_room(const LcTrackedMessage *msg);
const gchar * lc_tracked_message_get_sender(const LcTrackedMessage *msg);
const gchar * lc_tracked_message_get_body_preview(const LcTrackedMessage *msg);
gint64        lc_tracked_message_get_received_at(const LcTrackedMessage *msg);

/**
 * lc_message_tracker_clear:
 * @self: an #LcMessageTracker
 *
 * Removes all in-flight messages from the tracker and persists the
 * empty state. Call this before an intentional restart so that no
 * messages are resumed on the next startup.
 */
void
lc_message_tracker_clear(LcMessageTracker *self);

/**
 * lc_message_tracker_list:
 * @self: an #LcMessageTracker
 *
 * Returns a list of all tracked messages. The list and its contents
 * are owned by the tracker; do not free the messages.
 *
 * Returns: (transfer container) (element-type LcTrackedMessage):
 *   a #GList of tracked messages. Free the list with g_list_free().
 */
GList *
lc_message_tracker_list(LcMessageTracker *self);

G_END_DECLS
