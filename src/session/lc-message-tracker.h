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

/**
 * LC_MESSAGE_TRACKER_BODY_MAX:
 *
 * The most of a message body the tracker keeps, in bytes. A longer
 * body is not stored, and the room is asked to send it again.
 *
 * Since: 0.52.0
 */
#define LC_MESSAGE_TRACKER_BODY_MAX ((gsize)65536)

/**
 * LC_MESSAGE_TRACKER_KEPT_MAX:
 *
 * The most body text one tracker keeps, in bytes, across every
 * message. Past this, a message keeps its preview only. Each message
 * is still bounded by %LC_MESSAGE_TRACKER_BODY_MAX.
 *
 * Since: 0.52.0
 */
#define LC_MESSAGE_TRACKER_KEPT_MAX ((gsize)16 * 1024 * 1024)

/**
 * LC_MESSAGE_TRACKER_RESUME_MAX_AGE:
 *
 * How long, in seconds, a tracked message may still be resumed.
 * Past this, a restart asks the room to send it again instead of
 * running it. One day. A row with no received time is already past it.
 *
 * Since: 0.53.0
 */
#define LC_MESSAGE_TRACKER_RESUME_MAX_AGE ((gint64)86400)

/**
 * LC_MESSAGE_TRACKER_RESUME_FUTURE_SLACK:
 *
 * How many seconds ahead of @now a received time may be and still be
 * resumed. Further ahead counts as already old. Clocks differ a little.
 *
 * Since: 0.53.0
 */
#define LC_MESSAGE_TRACKER_RESUME_FUTURE_SLACK ((gint64)300)

/**
 * LC_MESSAGE_TRACKER_ID_MAX:
 *
 * The most bytes of an id, a channel, a room or a sender that still
 * count as known. A longer value is kept whole and the row asks again.
 * It is not cut down to this length.
 *
 * Since: 0.53.0
 */
#define LC_MESSAGE_TRACKER_ID_MAX ((gsize)1024)

/**
 * LcResumeDisposition:
 * @LC_RESUME_WAIT: the channel is not up yet and the row is young enough to keep
 * @LC_RESUME_ASK: tell the room to send the message again, and drop the row
 * @LC_RESUME_DROP: drop the row without telling the room
 * @LC_RESUME_RUN: resume the turn with the facts that were stored
 *
 * What a restart should do with one tracked message. An unknown fact
 * is never %LC_RESUME_RUN: a restored turn is not more trusted than
 * the one that was stored.
 *
 * Since: 0.53.0
 */
typedef enum {
    LC_RESUME_WAIT = 0,
    LC_RESUME_ASK,
    LC_RESUME_DROP,
    LC_RESUME_RUN
} LcResumeDisposition;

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
 * lc_tracked_message_free:
 * @msg: (nullable): a tracked message
 *
 * Frees one tracked message the caller owns. The messages
 * lc_message_tracker_list() returns are that.
 *
 * Since: 0.53.0
 */
void lc_tracked_message_free(LcTrackedMessage *msg);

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
 * Returns: (transfer full): the auto-generated message ID.
 *   Free it with g_free().
 */
gchar *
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
 * lc_message_tracker_add_tracked:
 * @self: an #LcMessageTracker
 * @session_key: the session key processing this message
 * @ai_session_id: (nullable): the CLI session id
 * @channel: the origin channel name
 * @room: (nullable): the origin room ID
 * @sender: the sender user ID
 * @body: (nullable): the full message body
 * @keep_body: %TRUE to store @body for a later resume
 *
 * Registers a new in-flight message. The turn is recorded as not
 * started. @body is stored only when @keep_body is %TRUE, @body is
 * not %NULL, and it is at most %LC_MESSAGE_TRACKER_BODY_MAX bytes.
 * Anything else keeps the preview only.
 *
 * Returns: (transfer full): the auto-generated message ID.
 *   Free it with g_free().
 *
 * Since: 0.52.0
 */
gchar *
lc_message_tracker_add_tracked(
    LcMessageTracker *self,
    const gchar      *session_key,
    const gchar      *ai_session_id,
    const gchar      *channel,
    const gchar      *room,
    const gchar      *sender,
    const gchar      *body,
    gboolean          keep_body
);

/**
 * lc_message_tracker_add_turn:
 * @self: an #LcMessageTracker
 * @session_key: the session key processing this message
 * @ai_session_id: (nullable): the CLI session id
 * @channel: the origin channel name
 * @room: (nullable): the origin room ID
 * @sender: the sender user ID
 * @body: (nullable): the full message body
 * @keep_body: %TRUE to store @body for a later resume
 * @relayed: %TRUE when a daemon delivered this turn
 * @message_id: (nullable): the channel message id, or %NULL when there is none
 * @thread_id: (nullable): the thread id, or %NULL when there is none
 * @task_id: (nullable): the task id, or %NULL when there is none
 * @task_cgroup: (nullable): the task cgroup, or %NULL when there is none
 * @session_dir: (nullable): the room directory, or %NULL when there is none
 *
 * Registers a new in-flight message and stores the facts a restored
 * turn needs. A %NULL id is stored as known to be absent. The body
 * rules are the same as lc_message_tracker_add_tracked().
 *
 * Returns: (transfer full): the auto-generated message ID.
 *   Free it with g_free().
 *
 * Since: 0.53.0
 */
gchar *
lc_message_tracker_add_turn(
    LcMessageTracker *self,
    const gchar      *session_key,
    const gchar      *ai_session_id,
    const gchar      *channel,
    const gchar      *room,
    const gchar      *sender,
    const gchar      *body,
    gboolean          keep_body,
    gboolean          relayed,
    const gchar      *message_id,
    const gchar      *thread_id,
    const gchar      *task_id,
    const gchar      *task_cgroup,
    const gchar      *session_dir
);

/**
 * lc_message_tracker_mark_started:
 * @self: an #LcMessageTracker
 * @message_id: the tracked message
 * @error: (nullable): return location for a #GError
 *
 * Records that this message's turn has reached the CLI. The write is
 * queued behind this message's own add and is durable before this
 * function returns. A message already marked started is left as it is.
 * An id that is not in the tracker, and a database that cannot record
 * the flag, return %TRUE and do not insert a row: the turn still runs,
 * and the flag stays unknown. A tracker with no database and no
 * persist directory returns %TRUE as well, and does not change the
 * flag: there is nothing to write. A real write error returns %FALSE
 * and the flag is not set. The tracker's lock protects memory only
 * and is not held across the write.
 *
 * Returns: %TRUE if the turn may run. %FALSE only when a real write
 *   failed.
 *
 * Since: 0.52.0
 */
gboolean
lc_message_tracker_mark_started(
    LcMessageTracker *self,
    const gchar      *message_id,
    GError          **error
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

/**
 * lc_message_tracker_adopt_yaml:
 * @self: an #LcMessageTracker
 * @db: the database the tracker will use
 * @database_is_new: %TRUE when this open created @db
 * @error: (nullable): return location for a #GError
 *
 * Attaches @db and loads the tracked messages from it. messages.yaml
 * is imported only when the metadata key messages_yaml_migrated is
 * absent, the messages table is empty, and @database_is_new is %TRUE.
 * The key is then set, including when there was no file to import, so
 * a file written beside the database later is not loaded. A key that
 * is already set wins over @database_is_new. An installation that has
 * run from the YAML file and now gets its first database is the
 * @database_is_new case, and is migrated once.
 *
 * Returns: %TRUE on success
 *
 * Since: 0.53.0
 */
gboolean
lc_message_tracker_adopt_yaml(
    LcMessageTracker *self,
    LcDatabase       *db,
    gboolean          database_is_new,
    GError          **error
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
 * lc_tracked_message_get_body:
 * @msg: (nullable): a tracked message
 *
 * Returns: (nullable): the full body, when it was kept
 *
 * Since: 0.52.0
 */
const gchar * lc_tracked_message_get_body(const LcTrackedMessage *msg);

/**
 * lc_tracked_message_get_body_kept:
 * @msg: (nullable): a tracked message
 *
 * Returns: -1 when unknown, 0 when the body was not kept, 1 when it was
 *
 * Since: 0.52.0
 */
gint          lc_tracked_message_get_body_kept(const LcTrackedMessage *msg);

/**
 * lc_tracked_message_get_turn_started:
 * @msg: (nullable): a tracked message
 *
 * Returns: -1 when unknown, 0 when the turn had not reached the CLI,
 *   1 when it had
 *
 * Since: 0.52.0
 */
gint          lc_tracked_message_get_turn_started(const LcTrackedMessage *msg);

/**
 * lc_tracked_message_get_turn_facts:
 * @msg: (nullable): a tracked message
 *
 * Returns: -1 when the facts below were not stored, 1 when they were.
 *   A row from before 0.53.0 is -1, and a resume asks the room again.
 *
 * Since: 0.53.0
 */
gint          lc_tracked_message_get_turn_facts(const LcTrackedMessage *msg);

/**
 * lc_tracked_message_get_relayed:
 * @msg: (nullable): a tracked message
 *
 * Returns: -1 when unknown, 0 when a person sent it, 1 when a daemon did.
 *   Unknown is resumed as relayed, so a daemon turn is not announced as
 *   a person's and its hop and budget limits stay.
 *
 * Since: 0.53.0
 */
gint          lc_tracked_message_get_relayed(const LcTrackedMessage *msg);

/**
 * lc_tracked_message_get_message_id:
 * @msg: (nullable): a tracked message
 *
 * Returns: (nullable): the channel message id. %NULL is unknown.
 *   "" was stored and there is none.
 *
 * Since: 0.53.0
 */
const gchar * lc_tracked_message_get_message_id(const LcTrackedMessage *msg);

/**
 * lc_tracked_message_get_thread_id:
 * @msg: (nullable): a tracked message
 *
 * Returns: (nullable): the thread id. %NULL is unknown. "" is none.
 *
 * Since: 0.53.0
 */
const gchar * lc_tracked_message_get_thread_id(const LcTrackedMessage *msg);

/**
 * lc_tracked_message_get_task_id:
 * @msg: (nullable): a tracked message
 *
 * Returns: (nullable): the task id. %NULL is unknown. "" is none.
 *
 * Since: 0.53.0
 */
const gchar * lc_tracked_message_get_task_id(const LcTrackedMessage *msg);

/**
 * lc_tracked_message_get_task_cgroup:
 * @msg: (nullable): a tracked message
 *
 * Returns: (nullable): the task cgroup. %NULL is unknown. "" is none.
 *
 * Since: 0.53.0
 */
const gchar * lc_tracked_message_get_task_cgroup(const LcTrackedMessage *msg);

/**
 * lc_tracked_message_get_session_dir:
 * @msg: (nullable): a tracked message
 *
 * Returns: (nullable): the room directory. %NULL is unknown. "" is none.
 *
 * Since: 0.53.0
 */
const gchar * lc_tracked_message_get_session_dir(const LcTrackedMessage *msg);

/**
 * lc_message_tracker_resume_disposition:
 * @msg: (nullable): a tracked message
 * @now: unix time, in seconds, to judge the age against
 * @channel_present: %TRUE when the origin channel is connected
 * @sender_allowed: %TRUE when the sender is still on the allow list
 *
 * Decides what a restart should do with @msg. @sender_allowed is the
 * caller's check of the lists that gate a turn (an email allow list,
 * a daemon injection list). A row older than
 * %LC_MESSAGE_TRACKER_RESUME_MAX_AGE is not run, and so is one more
 * than %LC_MESSAGE_TRACKER_RESUME_FUTURE_SLACK seconds ahead of @now.
 * A missing channel that is still young is kept. Unknown facts are
 * not run. A body, id or path past its limit is unknown, not shortened.
 *
 * Returns: the disposition
 *
 * Since: 0.53.0
 */
LcResumeDisposition lc_message_tracker_resume_disposition(
    const LcTrackedMessage *msg,
    gint64                  now,
    gboolean                channel_present,
    gboolean                sender_allowed);

/**
 * lc_message_tracker_resume_apply:
 * @msg: (nullable): a tracked message
 * @resume: (nullable): the message a resume is about to run
 *
 * Copies the stored facts onto @resume. The sender is not trusted and
 * may not use an override. An unknown relayed flag is set, so the turn
 * is not announced as a person's. A fact that was not stored is left
 * unset. An empty stored id is left unset. @resume's thread id is not
 * changed here: pass lc_tracked_message_get_thread_id() to
 * lc_inbound_message_new().
 *
 * Since: 0.53.0
 */
void lc_message_tracker_resume_apply(
    const LcTrackedMessage *msg,
    LcInboundMessage       *resume);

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
 * Returns a copy of every tracked message. The caller frees the
 * list and each message. The copies stay valid after the tracker
 * drops the row.
 *
 * Returns: (transfer full) (element-type LcTrackedMessage): a #GList
 *   of copies. Free it with g_list_free_full() and
 *   lc_tracked_message_free().
 */
GList *
lc_message_tracker_list(LcMessageTracker *self);

G_END_DECLS
