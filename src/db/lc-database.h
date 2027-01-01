/*
 * lc-database.h - Abstract database interface
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * LcDatabase is a GObject interface that defines the storage contract
 * for sessions, messages, and audit entries. Concrete backends (e.g.
 * LcSqliteDatabase) implement this interface so the rest of the
 * codebase remains storage-agnostic.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

#define LC_TYPE_DATABASE (lc_database_get_type())
G_DECLARE_INTERFACE(LcDatabase, lc_database, LC, DATABASE, GObject)

/* Forward declaration: get_inbox_item() returns one of these by value
 * from the vtable, which is declared before the row types below. */
typedef struct _LcDbInboxItem LcDbInboxItem;

/**
 * LcDatabaseInterface:
 * @parent_iface: the parent interface
 * @open: open or create the database at the configured path
 * @close: close the database connection
 * @is_open: check whether the database connection is active
 * @exec: execute a raw SQL statement (for migrations/admin)
 * @save_session: persist or update a session record
 * @load_sessions: load all active sessions
 * @save_archived_session: persist an archived session record
 * @load_archived_sessions: load all archived sessions
 * @remove_session: delete or mark a session as inactive
 * @remove_archived_session: delete an archived session by UUID
 * @save_message: persist a tracked message
 * @load_messages: load all in-flight messages
 * @remove_message: delete a tracked message by ID
 * @load_next_seq: load the next message sequence counter
 * @save_next_seq: persist the message sequence counter
 * @add_audit_entry: append an audit log entry
 * @query_audit: query audit entries with filters
 * @add_skill_run: append a skill activation record
 * @query_skill_runs: query skill runs with filters
 * @add_token_usage: append a token/cost usage record
 * @query_token_usage: query token usage with filters
 * @add_inbox_item: append an inbox item, returning its new id
 * @query_inbox_items: query inbox items with filters
 * @get_inbox_item: fetch a single inbox item by id
 * @update_inbox_item: change an item's state and/or answer
 * @delete_inbox_item: remove an item permanently
 * @set_session_last_activity: store a session's inactivity clock
 * @save_session_generation: persist a session if @generation is newer
 * @deactivate_session_generation: mark a session inactive at @generation
 * @persist_generation_floor: highest generation already stored
 * @replace_archived_generation: replace the archive if @generation is newer
 * @drop_session_generation: forget one session by key, its archived rows
 *   and (Since 0.31.0) its per-turn records
 * @add_turn_record: record which CLI session a successful turn left,
 *   pruning the session's oldest records past a bound (Since 0.31.0)
 * @get_turn_record: look up the record of the turn that answered one
 *   message (Since 0.31.0)
 * @add_token_usage_total: append a usage record priced by the provider's
 *   running total, storing the step from the previous total of the same
 *   provider session (Since 0.33.0)
 *
 * The virtual table for the #LcDatabase interface.
 *
 * ABI note: new vfuncs are appended and @_reserved is re-grown to keep
 * headroom.  0.24.0 took four of the original eight (skill runs, token
 * usage) and 0.25.0 took the remaining four (inbox), so that pad was
 * exhausted and was grown again afterwards.  0.30.14 appends
 * set_session_last_activity, then the generation-checked session
 * writes, and the pad below is two.  0.30.18 appends
 * drop_session_generation and leaves one.  0.31.0 appends the two
 * per-turn record vfuncs and grows the pad back to two.  0.33.0 appends
 * add_token_usage_total and grows the pad back to two.
 *
 * Growing the pad rather than exhausting it is safe for an interface
 * vtable, which is not the same situation as an instance or class
 * struct.  GLib allocates this vtable at the size liblc registered, and
 * appending never moves an existing field's offset -- so an out-of-tree
 * implementation compiled against older headers still writes and reads
 * every field it knows about at the same place.  What would break ABI
 * is reordering or inserting in the middle, which is exactly what the
 * pad exists to avoid; running the pad to zero just means the next
 * feature has to make this decision under pressure.
 */
struct _LcDatabaseInterface {
    GTypeInterface parent_iface;

    /* lifecycle */
    gboolean (*open)     (LcDatabase *self, const gchar *path, GError **error);
    void     (*close)    (LcDatabase *self);
    gboolean (*is_open)  (LcDatabase *self);
    gboolean (*exec)     (LcDatabase  *self,
                          const gchar *sql,
                          GError     **error);

    /* session persistence */
    gboolean (*save_session)        (LcDatabase  *self,
                                     const gchar *session_key,
                                     const gchar *ai_session_id,
                                     const gchar *sender,
                                     const gchar *channel,
                                     const gchar *room,
                                     const gchar *prompt_preview,
                                     gint64       created_at,
                                     GError     **error);
    GPtrArray * (*load_sessions)    (LcDatabase *self, GError **error);
    gboolean (*remove_session)      (LcDatabase *self, const gchar *session_key,
                                     GError **error);

    /* archived sessions */
    gboolean (*save_archived_session) (LcDatabase  *self,
                                       const gchar *key,
                                       const gchar *ai_session_id,
                                       const gchar *prompt_preview,
                                       gint64       created_at,
                                       gint64       closed_at,
                                       GError     **error);
    GPtrArray * (*load_archived_sessions) (LcDatabase *self, GError **error);
    gboolean (*remove_archived_session)   (LcDatabase  *self,
                                           const gchar *ai_session_id,
                                           GError     **error);

    /* message tracking */
    gboolean (*save_message)   (LcDatabase  *self,
                                const gchar *id,
                                const gchar *session_key,
                                const gchar *ai_session_id,
                                const gchar *channel,
                                const gchar *room,
                                const gchar *sender,
                                const gchar *body_preview,
                                gint64       received_at,
                                GError     **error);
    GPtrArray * (*load_messages) (LcDatabase *self, GError **error);
    gboolean (*remove_message)   (LcDatabase  *self, const gchar *id,
                                  GError     **error);
    guint    (*load_next_seq)    (LcDatabase *self);
    gboolean (*save_next_seq)    (LcDatabase *self, guint seq, GError **error);

    /* audit log */
    gboolean (*add_audit_entry) (LcDatabase  *self,
                                 const gchar *action,
                                 const gchar *channel,
                                 const gchar *room,
                                 const gchar *sender,
                                 const gchar *session_key,
                                 const gchar *detail,
                                 GError     **error);
    GPtrArray * (*query_audit)  (LcDatabase  *self,
                                 const gchar *action,
                                 const gchar *channel,
                                 const gchar *sender,
                                 gint64       since,
                                 gint         limit,
                                 GError     **error);

    /* skill runs (Since 0.24.0) */
    gboolean (*add_skill_run)    (LcDatabase  *self,
                                  const gchar *skill_name,
                                  const gchar *session_key,
                                  const gchar *channel,
                                  const gchar *room,
                                  const gchar *sender,
                                  const gchar *trigger_matched,
                                  const gchar *outcome,
                                  const gchar *detail,
                                  gint64       recorded_at,
                                  GError     **error);
    GPtrArray * (*query_skill_runs) (LcDatabase  *self,
                                     const gchar *skill_name,
                                     const gchar *outcome,
                                     gint64       since,
                                     gint         limit,
                                     GError     **error);

    /* token usage (Since 0.24.0) */
    gboolean (*add_token_usage)  (LcDatabase  *self,
                                  const gchar *session_key,
                                  const gchar *channel,
                                  const gchar *room,
                                  const gchar *provider,
                                  const gchar *model,
                                  gint64       input_tokens,
                                  gint64       output_tokens,
                                  gint64       cost_usd_micros,
                                  gint64       recorded_at,
                                  GError     **error);
    GPtrArray * (*query_token_usage) (LcDatabase  *self,
                                      const gchar *model,
                                      const gchar *channel,
                                      gint64       since,
                                      gint         limit,
                                      GError     **error);

    /* inbox (Since 0.25.0) */
    gint64   (*add_inbox_item)    (LcDatabase  *self,
                                   const gchar *session_key,
                                   const gchar *agent,
                                   const gchar *kind,
                                   const gchar *title,
                                   const gchar *body,
                                   const gchar *priority,
                                   gint64       due_at,
                                   const gchar *links,
                                   gint64       created_at,
                                   GError     **error);
    GPtrArray * (*query_inbox_items) (LcDatabase  *self,
                                      const gchar *state,
                                      const gchar *kind,
                                      const gchar *session_key,
                                      gint64       since,
                                      gint         limit,
                                      GError     **error);
    LcDbInboxItem * (*get_inbox_item) (LcDatabase *self,
                                       gint64      id,
                                       GError    **error);
    gboolean (*update_inbox_item)  (LcDatabase  *self,
                                    gint64       id,
                                    const gchar *state,
                                    const gchar *answer,
                                    gint64       answered_at,
                                    GError     **error);
    gboolean (*delete_inbox_item)  (LcDatabase *self,
                                    gint64      id,
                                    GError    **error);

    /* session inactivity clock (Since 0.30.14) */
    gboolean (*set_session_last_activity) (LcDatabase  *self,
                                           const gchar *session_key,
                                           gint64       last_activity,
                                           GError     **error);

    /*
     * Generation-checked session writes (Since 0.30.14).  A snapshot
     * applies only while its generation is still the newest one stored
     * for that row, so a deactivation that landed after the snapshot
     * was taken is not undone when the worker writes.
     */
    gboolean (*save_session_generation) (LcDatabase  *self,
                                         const gchar *session_key,
                                         const gchar *ai_session_id,
                                         const gchar *sender,
                                         const gchar *channel,
                                         const gchar *room,
                                         const gchar *prompt_preview,
                                         gint64       created_at,
                                         gint64       last_activity,
                                         gint64       generation,
                                         GError     **error);
    gboolean (*deactivate_session_generation) (LcDatabase  *self,
                                               const gchar *session_key,
                                               gint64       generation,
                                               GError     **error);
    gboolean (*persist_generation_floor) (LcDatabase *self,
                                          gint64     *generation,
                                          GError    **error);
    gboolean (*replace_archived_generation) (LcDatabase *self,
                                             GPtrArray  *rows,
                                             gint64      generation,
                                             GError    **error);

    /* drop one session by key (Since 0.30.18) */
    gboolean (*drop_session_generation) (LcDatabase  *self,
                                         const gchar *session_key,
                                         gint64       generation,
                                         gboolean    *existed,
                                         GError     **error);

    /* per-turn CLI session records (Since 0.31.0) */
    gboolean (*add_turn_record) (LcDatabase  *self,
                                 const gchar *session_key,
                                 const gchar *login,
                                 const gchar *message_id,
                                 const gchar *cli_session_id,
                                 gint64       recorded_at,
                                 guint        keep,
                                 GError     **error);
    gboolean (*get_turn_record) (LcDatabase  *self,
                                 const gchar *session_key,
                                 const gchar *message_id,
                                 gboolean    *found,
                                 gchar      **login,
                                 gchar      **cli_session_id,
                                 gint64      *recorded_at,
                                 GError     **error);

    gboolean (*add_token_usage_total) (LcDatabase  *self,
                                       const gchar *session_key,
                                       const gchar *channel,
                                       const gchar *room,
                                       const gchar *provider,
                                       const gchar *model,
                                       gint64       input_tokens,
                                       gint64       output_tokens,
                                       const gchar *provider_session,
                                       gint64       provider_total_micros,
                                       gint64       recorded_at,
                                       GError     **error);

    /* totals the database adds up (Since 0.47.0; the two slots that were
     * reserved) */
    gboolean (*count_rows) (LcDatabase *self,
                            gint64     *messages,
                            gint64     *audit_entries,
                            GError    **error);
    GPtrArray * (*sum_token_usage) (LcDatabase *self, GError **error);

    /* which CLI a stored conversation's ids belong to (Since 0.48.0) */
    gboolean (*set_session_logins) (LcDatabase  *self,
                                    const gchar *session_key,
                                    const gchar *ai_session_id,
                                    const gchar *ai_logins,
                                    GError     **error);

    /*
     * The full tracked message, including whether its text was kept
     * and whether its turn reached the CLI (Since 0.52.0).
     * body_kept and turn_started are -1 when unknown, 0 for no, 1 for
     * yes. A backend that leaves these slots NULL keeps the older
     * save, which stores neither.
     */
    gboolean (*save_message_resume) (LcDatabase  *self,
                                     const gchar *id,
                                     const gchar *session_key,
                                     const gchar *ai_session_id,
                                     const gchar *channel,
                                     const gchar *room,
                                     const gchar *sender,
                                     const gchar *body_preview,
                                     gint64       received_at,
                                     const gchar *body,
                                     gint         body_kept,
                                     gint         turn_started,
                                     GError     **error);
    gboolean (*mark_message_started) (LcDatabase  *self,
                                      const gchar *id,
                                      GError     **error);

    /*
     * A row in the metadata table (Since 0.53.0).  meta_get returns
     * NULL when the key is absent.  A backend that leaves these NULL
     * does not store the key.
     */
    gchar *  (*meta_get) (LcDatabase  *self,
                          const gchar *key,
                          GError     **error);
    gboolean (*meta_set) (LcDatabase  *self,
                          const gchar *key,
                          const gchar *value,
                          GError     **error);

    /* This open created the database (Since 0.53.0). */
    gboolean (*was_created) (LcDatabase *self);

    /*
     * The facts a restored turn needs (Since 0.53.0). turn_facts is
     * -1 when they were not stored and 1 when the text columns are
     * authoritative. relayed is -1 unknown, 0 no, 1 yes. A NULL text
     * is unknown; "" is known to be absent. A backend that leaves
     * this NULL falls back to save_message_resume(), which does not
     * record the facts.
     */
    gboolean (*save_message_turn) (LcDatabase  *self,
                                   const gchar *id,
                                   const gchar *session_key,
                                   const gchar *ai_session_id,
                                   const gchar *channel,
                                   const gchar *room,
                                   const gchar *sender,
                                   const gchar *body_preview,
                                   gint64       received_at,
                                   const gchar *body,
                                   gint         body_kept,
                                   gint         turn_started,
                                   gint         relayed,
                                   const gchar *message_id,
                                   const gchar *thread_id,
                                   const gchar *task_id,
                                   const gchar *task_cgroup,
                                   const gchar *session_dir,
                                   gint         turn_facts,
                                   GError     **error);
};

/* ---- Convenience wrappers ---- */

gboolean    lc_database_open      (LcDatabase *self, const gchar *path,
                                   GError **error);
void        lc_database_close     (LcDatabase *self);
gboolean    lc_database_is_open   (LcDatabase *self);
gboolean    lc_database_exec      (LcDatabase *self, const gchar *sql,
                                   GError **error);

/* sessions */
gboolean    lc_database_save_session    (LcDatabase  *self,
                                         const gchar *session_key,
                                         const gchar *ai_session_id,
                                         const gchar *sender,
                                         const gchar *channel,
                                         const gchar *room,
                                         const gchar *prompt_preview,
                                         gint64       created_at,
                                         GError     **error);
/**
 * lc_database_load_sessions:
 * @self: the instance to query
 * @error: (nullable): return location for an error
 *
 * Returns: (transfer full) (element-type LcDbSession): the query result, released with g_ptr_array_unref()
 */
GPtrArray * lc_database_load_sessions   (LcDatabase *self, GError **error);
gboolean    lc_database_remove_session  (LcDatabase *self, const gchar *key,
                                         GError **error);

/**
 * lc_database_set_session_last_activity:
 * @self: the database
 * @session_key: the session row to update
 * @last_activity: unix time, in seconds, of the last activity
 * @error: (nullable): return location for a #GError
 *
 * Stores the inactivity clock on an existing session row. A row
 * written before this column existed has no clock. Loaders treat a
 * missing clock as "now", not as the epoch, so old rows are not all
 * expired on the first restart after the column appears.
 *
 * Does not reactivate a row. lc_database_remove_session() marks a
 * row inactive and leaves it in place so the history is still there.
 *
 * Returns: %TRUE if a row was updated
 *
 * Since: 0.30.14
 */
gboolean    lc_database_set_session_last_activity (LcDatabase  *self,
                                                   const gchar *session_key,
                                                   gint64       last_activity,
                                                   GError     **error);

/**
 * lc_database_save_session_generation:
 * @self: the database
 * @session_key: the session key
 * @ai_session_id: (nullable): the AI session id
 * @sender: (nullable): the sender
 * @channel: (nullable): the channel
 * @room: (nullable): the room
 * @prompt_preview: (nullable): a short preview of the prompt
 * @created_at: unix time the session was created, or 0
 * @last_activity: unix time of the last activity, or 0 to leave a stored clock unchanged
 * @generation: the persist generation of this write
 * @error: (nullable): return location for a #GError
 *
 * Inserts or updates a session row and marks it active, but only when
 * @generation is strictly newer than the generation stored on the row.
 * A deactivation, or a later save, that already committed a higher
 * generation is left as it is: this write does not set active back to
 * 1 and does not replace the newer columns.
 *
 * A row that does not exist yet is inserted at @generation. A
 * deactivation of a key that has no row yet inserts an inactive row at
 * a newer generation, so this insert cannot recreate it afterwards.
 *
 * An out-of-tree #LcDatabase that does not implement this vfunc is
 * written with save_session() and, when @last_activity is positive
 * and set_session_last_activity() exists, that clock is stored too.
 * That fallback does not compare generations, so a newer row can be
 * overwritten. A backend with neither vfunc returns %FALSE and a
 * #GError, not a critical. Both in-tree backends implement this vfunc.
 *
 * Returns: %TRUE if the statement succeeded, including when the row was
 * left unchanged because a newer generation was already stored
 *
 * Since: 0.30.14
 */
gboolean    lc_database_save_session_generation (LcDatabase  *self,
                                                 const gchar *session_key,
                                                 const gchar *ai_session_id,
                                                 const gchar *sender,
                                                 const gchar *channel,
                                                 const gchar *room,
                                                 const gchar *prompt_preview,
                                                 gint64       created_at,
                                                 gint64       last_activity,
                                                 gint64       generation,
                                                 GError     **error);

/**
 * lc_database_deactivate_session_generation:
 * @self: the database
 * @session_key: the session key
 * @generation: the persist generation of this deactivation
 * @error: (nullable): return location for a #GError
 *
 * Marks the session inactive without deleting it, and stores
 * @generation on the row. A save whose generation is older does not
 * make the row active again. When no row exists yet, an inactive row
 * is inserted so a snapshot that has not been written cannot create an
 * active one afterwards.
 *
 * Does nothing to a row whose stored generation is already newer.
 *
 * An out-of-tree #LcDatabase that does not implement this vfunc is
 * deactivated with remove_session(). That older call marks the row
 * inactive and leaves it, or deletes it, according to the backend. It
 * does not store @generation. A backend with neither vfunc returns
 * %FALSE and a #GError, not a critical.
 *
 * Returns: %TRUE if the statement succeeded, including when the row was
 * left unchanged
 *
 * Since: 0.30.14
 */
gboolean    lc_database_deactivate_session_generation (LcDatabase  *self,
                                                       const gchar *session_key,
                                                       gint64       generation,
                                                       GError     **error);

/**
 * lc_database_drop_session_generation:
 * @self: the database
 * @session_key: the session key
 * @generation: the persist generation of this drop
 * @existed: (out) (optional): set to %TRUE when an active row for
 *   @session_key was there to drop
 * @error: (nullable): return location for a #GError
 *
 * Forgets one session: everything its row held -- the AI session id,
 * sender, channel, room, preview and clocks -- every archived
 * session stored under @session_key and (Since 0.31.0) every per-turn
 * record lc_database_add_turn_record() kept for it, in one transaction.
 *
 * What is left is a tombstone: the key, inactive, at @generation.  It
 * is not a DELETE on purpose.  A save snapshotted before the drop and
 * written after it carries an older generation; against a tombstone it
 * loses the comparison, while against no row at all it would insert the
 * dropped conversation back as active, and the next restart would resume
 * it.  The archive generation moves to @generation for the same reason,
 * so an older archive snapshot does not put the archived rows back.
 *
 * A newer row (stored generation at or above @generation) is left alone;
 * its archived rows are still deleted.  A backend without the vfunc
 * falls back to lc_database_deactivate_session_generation(), which
 * leaves the row's contents, and reports @existed as %FALSE.
 *
 * Returns: %TRUE if the statements succeeded
 *
 * Since: 0.30.18
 */
gboolean    lc_database_drop_session_generation (LcDatabase  *self,
                                                 const gchar *session_key,
                                                 gint64       generation,
                                                 gboolean    *existed,
                                                 GError     **error);

/**
 * lc_database_add_turn_record:
 * @self: the database
 * @session_key: the libreclaw session the turn ran in
 * @login: the login that ran the turn: the CLI type and its config
 *   directory, as #LcSession keys its CLI session ids
 * @message_id: the id of the inbound message the turn answered
 * @cli_session_id: the CLI session id the turn left the client on
 * @recorded_at: when, in unix seconds
 * @keep: how many records @session_key keeps; the oldest past it are
 *   deleted.  0 keeps none, and nothing is written.
 * @error: (nullable): return location for a #GError
 *
 * Records one successful turn, so a later fork can resume the CLI
 * session exactly as that turn left it.  The insert and the pruning run
 * in one transaction.  A second record for the same @session_key and
 * @message_id replaces the first and counts as the newest.
 *
 * A backend without the vfunc stores nothing and returns %TRUE: it has
 * no records, and a fork against it finds none.
 *
 * Returns: %TRUE if the statements succeeded
 *
 * Since: 0.31.0
 */
gboolean    lc_database_add_turn_record (LcDatabase  *self,
                                         const gchar *session_key,
                                         const gchar *login,
                                         const gchar *message_id,
                                         const gchar *cli_session_id,
                                         gint64       recorded_at,
                                         guint        keep,
                                         GError     **error);

/**
 * lc_database_get_turn_record:
 * @self: the database
 * @session_key: the libreclaw session
 * @message_id: the inbound message whose turn is wanted
 * @found: (out): whether there is a record
 * @login: (out) (optional) (transfer full) (nullable): the login that ran
 *   the turn
 * @cli_session_id: (out) (optional) (transfer full) (nullable): the CLI
 *   session id the turn left
 * @recorded_at: (out) (optional): when, in unix seconds
 * @error: (nullable): return location for a #GError
 *
 * Looks up the record lc_database_add_turn_record() wrote for the turn
 * that answered @message_id in @session_key.  No record is not an
 * error: @found is %FALSE and the call returns %TRUE.
 *
 * Returns: %TRUE if the query succeeded
 *
 * Since: 0.31.0
 */
gboolean    lc_database_get_turn_record (LcDatabase  *self,
                                         const gchar *session_key,
                                         const gchar *message_id,
                                         gboolean    *found,
                                         gchar      **login,
                                         gchar      **cli_session_id,
                                         gint64      *recorded_at,
                                         GError     **error);

/**
 * lc_database_persist_generation_floor:
 * @self: the database
 * @generation: (out): the highest generation already stored
 * @error: (nullable): return location for a #GError
 *
 * The greater of the highest sessions.generation and the archive
 * generation. A process that has just opened the database starts its
 * counter above this, so a new save is newer than every row already
 * stored.
 *
 * An out-of-tree #LcDatabase that does not implement this vfunc
 * reports a floor of 0 and returns %TRUE. The caller still must not
 * hand out a generation older than one it has already used.
 *
 * Returns: %TRUE if the query succeeded
 *
 * Since: 0.30.14
 */
gboolean    lc_database_persist_generation_floor (LcDatabase *self,
                                                  gint64     *generation,
                                                  GError    **error);

/**
 * lc_database_replace_archived_generation:
 * @self: the database
 * @rows: (nullable) (element-type LcDbArchivedSession) (transfer none): the archive to store
 * @generation: the persist generation of this archive
 * @error: (nullable): return location for a #GError
 *
 * Replaces every archived-session row with @rows when @generation is
 * strictly newer than the archive generation already stored. An older
 * snapshot does not delete rows written by a later save. The check and
 * the replace commit together.
 *
 * An out-of-tree #LcDatabase that does not implement this vfunc
 * deletes every archived row and inserts @rows, with no generation
 * check and no transaction. That fallback needs exec() and
 * save_archived_session(). If either is missing the call returns
 * %FALSE and a #GError, not a critical.
 *
 * Returns: %TRUE if the statement succeeded, including when nothing was
 * written because a newer generation was already stored
 *
 * Since: 0.30.14
 */
gboolean    lc_database_replace_archived_generation (LcDatabase *self,
                                                     GPtrArray  *rows,
                                                     gint64      generation,
                                                     GError    **error);

/* archived sessions */
gboolean    lc_database_save_archived_session   (LcDatabase  *self,
                                                 const gchar *key,
                                                 const gchar *ai_session_id,
                                                 const gchar *prompt_preview,
                                                 gint64       created_at,
                                                 gint64       closed_at,
                                                 GError     **error);
/**
 * lc_database_load_archived_sessions:
 * @self: the instance to query
 * @error: (nullable): return location for an error
 *
 * Returns: (transfer full) (element-type LcDbArchivedSession): the query result, released with g_ptr_array_unref()
 */
GPtrArray * lc_database_load_archived_sessions  (LcDatabase *self,
                                                 GError **error);
gboolean    lc_database_remove_archived_session (LcDatabase  *self,
                                                 const gchar *ai_session_id,
                                                 GError     **error);

/* messages */
gboolean    lc_database_save_message    (LcDatabase  *self,
                                         const gchar *id,
                                         const gchar *session_key,
                                         const gchar *ai_session_id,
                                         const gchar *channel,
                                         const gchar *room,
                                         const gchar *sender,
                                         const gchar *body_preview,
                                         gint64       received_at,
                                         GError     **error);
/**
 * lc_database_load_messages:
 * @self: the instance to query
 * @error: (nullable): return location for an error
 *
 * Returns: (transfer full) (element-type LcDbMessage): the query result, released with g_ptr_array_unref()
 */
GPtrArray * lc_database_load_messages   (LcDatabase *self, GError **error);
gboolean    lc_database_remove_message  (LcDatabase *self, const gchar *id,
                                         GError **error);
guint       lc_database_load_next_seq   (LcDatabase *self);
gboolean    lc_database_save_next_seq   (LcDatabase *self, guint seq,
                                         GError **error);

/**
 * lc_database_save_message_resume:
 * @self: an #LcDatabase
 * @id: the message id
 * @session_key: the session key
 * @ai_session_id: (nullable): the CLI session id
 * @channel: (nullable): the origin channel
 * @room: (nullable): the origin room
 * @sender: (nullable): the sender
 * @body_preview: (nullable): the short preview
 * @received_at: when the message was tracked, unix seconds
 * @body: (nullable): the full text, when it was kept
 * @body_kept: -1 unknown, 0 not kept, 1 kept
 * @turn_started: -1 unknown, 0 not started, 1 started
 * @error: (nullable): return location for a #GError
 *
 * Writes the tracked message, including the text and the two flags.
 * A negative flag is stored as unknown. A backend without this
 * operation falls back to lc_database_save_message(), which leaves
 * the new columns unknown.
 *
 * Returns: %TRUE on success
 *
 * Since: 0.52.0
 */
gboolean    lc_database_save_message_resume (LcDatabase  *self,
                                             const gchar *id,
                                             const gchar *session_key,
                                             const gchar *ai_session_id,
                                             const gchar *channel,
                                             const gchar *room,
                                             const gchar *sender,
                                             const gchar *body_preview,
                                             gint64       received_at,
                                             const gchar *body,
                                             gint         body_kept,
                                             gint         turn_started,
                                             GError     **error);

/**
 * lc_database_mark_message_started:
 * @self: an #LcDatabase
 * @id: the message id
 * @error: (nullable): return location for a #GError
 *
 * Records that @id's turn has reached the CLI. The change is durable
 * before this function returns. A backend without this operation
 * fails with %LC_ERROR_UNSUPPORTED.
 *
 * Returns: %TRUE if a row was updated
 *
 * Since: 0.52.0
 */
gboolean    lc_database_mark_message_started (LcDatabase  *self,
                                              const gchar *id,
                                              GError     **error);

/**
 * lc_database_meta_get:
 * @self: an #LcDatabase
 * @key: the metadata key
 * @error: (nullable): return location for a #GError
 *
 * Reads one row of the metadata table.
 *
 * Returns: (transfer full) (nullable): the value, or %NULL when the
 * key is absent. A backend without this operation fails with
 * %LC_ERROR_UNSUPPORTED.
 *
 * Since: 0.53.0
 */
gchar *     lc_database_meta_get (LcDatabase  *self,
                                  const gchar *key,
                                  GError     **error);

/**
 * lc_database_meta_set:
 * @self: an #LcDatabase
 * @key: the metadata key
 * @value: the value to store
 * @error: (nullable): return location for a #GError
 *
 * Writes one row of the metadata table, replacing a value that is
 * already stored under @key.
 *
 * Returns: %TRUE on success. A backend without this operation fails
 * with %LC_ERROR_UNSUPPORTED.
 *
 * Since: 0.53.0
 */
gboolean    lc_database_meta_set (LcDatabase  *self,
                                  const gchar *key,
                                  const gchar *value,
                                  GError     **error);

/**
 * lc_database_was_created:
 * @self: an #LcDatabase
 *
 * Whether this open created the database. For SQLite that is a file
 * that was not there, or an in-memory database. For PostgreSQL that
 * is a database with no libreclaw rows yet. A backend without this
 * operation reports %FALSE.
 *
 * Returns: %TRUE if this open created the database
 *
 * Since: 0.53.0
 */
gboolean    lc_database_was_created (LcDatabase *self);

/**
 * lc_database_save_message_turn:
 * @self: an #LcDatabase
 * @id: the message id
 * @session_key: the session key
 * @ai_session_id: (nullable): the CLI session id
 * @channel: (nullable): the origin channel
 * @room: (nullable): the origin room
 * @sender: (nullable): the sender
 * @body_preview: (nullable): the short preview
 * @received_at: when the message was tracked, unix seconds
 * @body: (nullable): the full text, when it was kept
 * @body_kept: -1 unknown, 0 not kept, 1 kept
 * @turn_started: -1 unknown, 0 not started, 1 started
 * @relayed: -1 unknown, 0 a person's turn, 1 a daemon turn
 * @message_id: (nullable): the channel message id, "" when known absent
 * @thread_id: (nullable): the thread id, "" when known absent
 * @task_id: (nullable): the task id, "" when known absent
 * @task_cgroup: (nullable): the task cgroup, "" when known absent
 * @session_dir: (nullable): the room directory, "" when known absent
 * @turn_facts: -1 when the facts were not stored, 1 when they were
 * @error: (nullable): return location for a #GError
 *
 * Writes the tracked message and the facts a restored turn needs.
 * A negative flag is stored as unknown. Once a row's facts are known,
 * a later write with @turn_facts not 1 leaves them. A backend without
 * this operation falls back to lc_database_save_message_resume(),
 * which leaves the facts unknown.
 *
 * Returns: %TRUE on success
 *
 * Since: 0.53.0
 */
gboolean    lc_database_save_message_turn (LcDatabase  *self,
                                           const gchar *id,
                                           const gchar *session_key,
                                           const gchar *ai_session_id,
                                           const gchar *channel,
                                           const gchar *room,
                                           const gchar *sender,
                                           const gchar *body_preview,
                                           gint64       received_at,
                                           const gchar *body,
                                           gint         body_kept,
                                           gint         turn_started,
                                           gint         relayed,
                                           const gchar *message_id,
                                           const gchar *thread_id,
                                           const gchar *task_id,
                                           const gchar *task_cgroup,
                                           const gchar *session_dir,
                                           gint         turn_facts,
                                           GError     **error);

/* audit */
gboolean    lc_database_add_audit_entry (LcDatabase  *self,
                                         const gchar *action,
                                         const gchar *channel,
                                         const gchar *room,
                                         const gchar *sender,
                                         const gchar *session_key,
                                         const gchar *detail,
                                         GError     **error);
/**
 * lc_database_count_rows:
 * @self: an #LcDatabase
 * @messages: (out) (optional): how many messages are stored
 * @audit_entries: (out) (optional): how many audit entries are stored
 * @error: (nullable): return location for an error
 *
 * Counts what is stored without reading it.
 *
 * Returns: %TRUE on success
 *
 * Since: 0.47.0
 */
gboolean    lc_database_count_rows         (LcDatabase  *self,
                                            gint64      *messages,
                                            gint64      *audit_entries,
                                            GError     **error);

/**
 * lc_database_query_audit:
 * @self: the instance to query
 * @action: the instance to query
 * @channel: the instance to query
 * @sender: the instance to query
 * @since: the instance to query
 * @limit: the instance to query
 * @error: (nullable): return location for an error
 *
 * Returns: (transfer full) (element-type LcDbAuditEntry): the query result, released with g_ptr_array_unref()
 */
GPtrArray * lc_database_query_audit     (LcDatabase  *self,
                                         const gchar *action,
                                         const gchar *channel,
                                         const gchar *sender,
                                         gint64       since,
                                         gint         limit,
                                         GError     **error);

/* skill runs (Since 0.24.0) */
gboolean    lc_database_add_skill_run   (LcDatabase  *self,
                                         const gchar *skill_name,
                                         const gchar *session_key,
                                         const gchar *channel,
                                         const gchar *room,
                                         const gchar *sender,
                                         const gchar *trigger_matched,
                                         const gchar *outcome,
                                         const gchar *detail,
                                         gint64       recorded_at,
                                         GError     **error);
/**
 * lc_database_query_skill_runs:
 * @self: the instance to query
 * @skill_name: the instance to query
 * @outcome: the instance to query
 * @since: the instance to query
 * @limit: the instance to query
 * @error: (nullable): return location for an error
 *
 * Returns: (transfer full) (element-type LcDbSkillRun): the query result, released with g_ptr_array_unref()
 */
GPtrArray * lc_database_query_skill_runs (LcDatabase  *self,
                                          const gchar *skill_name,
                                          const gchar *outcome,
                                          gint64       since,
                                          gint         limit,
                                          GError     **error);

/* token usage (Since 0.24.0) */
gboolean    lc_database_add_token_usage (LcDatabase  *self,
                                         const gchar *session_key,
                                         const gchar *channel,
                                         const gchar *room,
                                         const gchar *provider,
                                         const gchar *model,
                                         gint64       input_tokens,
                                         gint64       output_tokens,
                                         gint64       cost_usd_micros,
                                         gint64       recorded_at,
                                         GError     **error);
/**
 * lc_database_query_token_usage:
 * @self: the instance to query
 * @model: the instance to query
 * @channel: the instance to query
 * @since: the instance to query
 * @limit: the instance to query
 * @error: (nullable): return location for an error
 *
 * Returns: (transfer full) (element-type LcDbTokenUsage): the query result, released with g_ptr_array_unref()
 */
GPtrArray * lc_database_query_token_usage (LcDatabase  *self,
                                           const gchar *model,
                                           const gchar *channel,
                                           gint64       since,
                                           gint         limit,
                                           GError     **error);

/**
 * lc_database_sum_token_usage:
 * @self: an #LcDatabase
 * @error: (nullable): return location for an error
 *
 * Adds up every recorded turn, one row for each model.  In such a row
 * the token counts and the cost are totals, @id is how many turns there
 * were, @recorded_at is when the last one ran, and every other member is
 * unset; the model is %NULL for turns recorded without one.  The rows are
 * in order of model.
 *
 * This is what a page that shows totals asks for:
 * lc_database_query_token_usage() without a limit reads the whole table.
 *
 * Returns: (transfer full) (nullable) (element-type LcDbTokenUsage): the
 *   totals, released with g_ptr_array_unref(), or %NULL on error
 *
 * Since: 0.47.0
 */
GPtrArray * lc_database_sum_token_usage   (LcDatabase  *self,
                                           GError     **error);

/**
 * lc_database_add_token_usage_total:
 * @self: an #LcDatabase
 * @session_key: (nullable): the session that ran the turn
 * @channel: (nullable): originating channel
 * @room: (nullable): originating room
 * @provider: (nullable): the backend that answered
 * @model: (nullable): the model that answered
 * @input_tokens: input tokens of the turn
 * @output_tokens: output tokens of the turn
 * @provider_session: (nullable): the provider's own session the total
 *   belongs to, such as Claude Code's CLI session id
 * @provider_total_micros: what @provider_session has cost so far, this
 *   turn included, in micro-dollars
 * @recorded_at: unix seconds
 * @error: (nullable): return location for an error
 *
 * Records a turn whose provider reports a running total rather than the
 * cost of the turn.  The row's cost is the step from the last total
 * recorded for @provider_session, so the rows of one provider session
 * add up to its latest total.  A total below the previous one means the
 * provider started its count again, and the turn cost all of it.  With
 * no earlier total, or no @provider_session (nothing was resumed), the
 * turn cost the whole total.
 *
 * The lookup and the insert are one transaction.  The row keeps
 * @provider_session and @provider_total_micros.
 *
 * Returns: %TRUE on success
 *
 * Since: 0.33.0
 */
gboolean    lc_database_add_token_usage_total (LcDatabase  *self,
                                               const gchar *session_key,
                                               const gchar *channel,
                                               const gchar *room,
                                               const gchar *provider,
                                               const gchar *model,
                                               gint64       input_tokens,
                                               gint64       output_tokens,
                                               const gchar *provider_session,
                                               gint64       provider_total_micros,
                                               gint64       recorded_at,
                                               GError     **error);

/* inbox (Since 0.25.0) */

/**
 * lc_database_add_inbox_item:
 * @self: an #LcDatabase
 * @session_key: (nullable): the filing session
 * @agent: (nullable): free-text label for who filed it
 * @kind: an %LC_INBOX_KIND_* value
 * @title: one-line summary; required
 * @body: (nullable): the detail
 * @priority: (nullable): an %LC_INBOX_PRIORITY_* value, defaults to normal
 * @due_at: unix seconds, or 0 for none
 * @links: (nullable): related references
 * @created_at: unix seconds, or 0 to stamp now
 * @error: (nullable): return location for a #GError
 *
 * Files a new item in state %LC_INBOX_STATE_NEW.
 *
 * Returns: the new item's id, or 0 on failure
 *
 * Since: 0.25.0
 */
gint64      lc_database_add_inbox_item  (LcDatabase  *self,
                                         const gchar *session_key,
                                         const gchar *agent,
                                         const gchar *kind,
                                         const gchar *title,
                                         const gchar *body,
                                         const gchar *priority,
                                         gint64       due_at,
                                         const gchar *links,
                                         gint64       created_at,
                                         GError     **error);

/**
 * lc_database_query_inbox_items:
 * @self: an #LcDatabase
 * @state: (nullable): filter by state
 * @kind: (nullable): filter by kind
 * @session_key: (nullable): filter to one session's items
 * @since: only items created at or after this unix time, or 0 for all
 * @limit: maximum rows, or <= 0 for the default cap
 * @error: (nullable): return location for a #GError
 *
 * Returns: (transfer full) (element-type LcDbInboxItem): newest first
 *
 * Since: 0.25.0
 */
GPtrArray * lc_database_query_inbox_items (LcDatabase  *self,
                                           const gchar *state,
                                           const gchar *kind,
                                           const gchar *session_key,
                                           gint64       since,
                                           gint         limit,
                                           GError     **error);

/**
 * lc_database_get_inbox_item:
 * @self: an #LcDatabase
 * @id: the item id
 * @error: (nullable): return location for a #GError
 *
 * Returns: (transfer full) (nullable): the item, or %NULL if no row has
 *   that id (which is not an error)
 *
 * Since: 0.25.0
 */
LcDbInboxItem * lc_database_get_inbox_item (LcDatabase *self,
                                            gint64      id,
                                            GError    **error);

/**
 * lc_database_update_inbox_item:
 * @self: an #LcDatabase
 * @id: the item id
 * @state: (nullable): new state, or %NULL to leave unchanged
 * @answer: (nullable): answer text, or %NULL to leave unchanged
 * @answered_at: unix seconds for the answer, or 0 to stamp now when
 *   @answer is given
 * @error: (nullable): return location for a #GError
 *
 * Updates an item in place and bumps its @updated_at.  Fails if no row
 * has that id, so a caller can tell "changed nothing" from "no such
 * item" without a second query.
 *
 * Returns: %TRUE on success
 *
 * Since: 0.25.0
 */
gboolean    lc_database_update_inbox_item (LcDatabase  *self,
                                           gint64       id,
                                           const gchar *state,
                                           const gchar *answer,
                                           gint64       answered_at,
                                           GError     **error);

/**
 * lc_database_delete_inbox_item:
 * @self: an #LcDatabase
 * @id: the item id
 * @error: (nullable): return location for a #GError
 *
 * Removes an item permanently.
 *
 * Distinct from setting %LC_INBOX_STATE_DISMISSED, which keeps the row
 * and its history.  Dismiss is the normal way to clear something you
 * have dealt with; this is for items that should not have been filed.
 *
 * Fails with %LC_ERROR_API_NOT_FOUND when no row has that id, so a
 * caller can tell "removed" from "was never there".
 *
 * Returns: %TRUE on success
 *
 * Since: 0.25.8
 */
gboolean    lc_database_delete_inbox_item (LcDatabase *self,
                                           gint64      id,
                                           GError    **error);

/**
 * lc_database_set_session_logins:
 * @self: an #LcDatabase
 * @session_key: the session
 * @ai_session_id: the id its row was saved with
 * @ai_logins: (nullable): #LcDbSession.ai_logins, or %NULL for none known
 * @error: (nullable): return location for a #GError
 *
 * Records which CLI and login has which id of a stored conversation.  Only
 * while the row holds @ai_session_id: another save may have come between,
 * and then there is nothing to do.  A save that changes the id clears what
 * was recorded.  A database without the function keeps none, and the ids
 * are taken for the configured CLI's, as those of older versions are.
 *
 * Returns: %FALSE with @error set when the write failed
 *
 * Since: 0.48.0
 */
gboolean    lc_database_set_session_logins (LcDatabase  *self,
                                            const gchar *session_key,
                                            const gchar *ai_session_id,
                                            const gchar *ai_logins,
                                            GError     **error);

/* ---- Row types returned by load functions ---- */

/**
 * LcDbSession:
 *
 * A row from the sessions table.  Returned in the #GPtrArray from
 * lc_database_load_sessions().  Free with lc_db_session_free().
 */
typedef struct {
    gchar  *session_key;
    gchar  *ai_session_id;
    gchar  *sender;
    gchar  *channel;
    gchar  *room;
    gchar  *prompt_preview;
    gint64  created_at;
    gint64  last_activity; /* unix seconds; 0 means the row has no clock */
    gchar  *ai_logins;     /* nullable: which CLI and login has which id of
                            * the conversation, a line each: ID, CLI,
                            * DIRECTORY and "?" for a guess, parted by tabs
                            * (Since 0.48.0) */
} LcDbSession;

LcDbSession * lc_db_session_new  (const gchar *session_key,
                                  const gchar *ai_session_id,
                                  const gchar *sender,
                                  const gchar *channel,
                                  const gchar *room,
                                  const gchar *prompt_preview,
                                  gint64       created_at);
void          lc_db_session_free (LcDbSession *row);

#define LC_TYPE_DB_SESSION (lc_db_session_get_type())
GType lc_db_session_get_type(void) G_GNUC_CONST;

/**
 * lc_db_session_copy:
 * @row: the row to copy
 *
 * Copies all fields, including independently owned strings.
 *
 * Returns: (transfer full): a deep copy of @row
 */
LcDbSession *lc_db_session_copy(const LcDbSession *row);


/**
 * LcDbArchivedSession:
 *
 * A row from the archived_sessions table.
 */
typedef struct {
    gchar  *key;
    gchar  *ai_session_id;
    gchar  *prompt_preview;
    gint64  created_at;
    gint64  closed_at;
    gchar  *ai_logins;     /* as in #LcDbSession (Since 0.48.0) */
} LcDbArchivedSession;

LcDbArchivedSession * lc_db_archived_session_new  (const gchar *key,
                                                   const gchar *ai_session_id,
                                                   const gchar *prompt_preview,
                                                   gint64       created_at,
                                                   gint64       closed_at);
void                  lc_db_archived_session_free  (LcDbArchivedSession *row);

#define LC_TYPE_DB_ARCHIVED_SESSION (lc_db_archived_session_get_type())
GType lc_db_archived_session_get_type(void) G_GNUC_CONST;

/**
 * lc_db_archived_session_copy:
 * @row: the row to copy
 *
 * Copies all fields, including independently owned strings.
 *
 * Returns: (transfer full): a deep copy of @row
 */
LcDbArchivedSession *lc_db_archived_session_copy(const LcDbArchivedSession *row);


/**
 * LcDbMessage:
 *
 * A row from the messages table.
 */
typedef struct {
    gchar  *id;
    gchar  *session_key;
    gchar  *ai_session_id;
    gchar  *channel;
    gchar  *room;
    gchar  *sender;
    gchar  *body_preview;
    gint64  received_at;
    gchar  *body;         /* full text when it was kept (Since 0.52.0) */
    gint    body_kept;    /* -1 unknown, 0 no, 1 yes (Since 0.52.0) */
    gint    turn_started; /* -1 unknown, 0 no, 1 yes (Since 0.52.0) */
    gint    relayed;      /* -1 unknown, 0 no, 1 yes (Since 0.53.0) */
    gchar  *message_id;   /* NULL unknown, "" absent (Since 0.53.0) */
    gchar  *thread_id;    /* NULL unknown, "" absent (Since 0.53.0) */
    gchar  *task_id;      /* NULL unknown, "" absent (Since 0.53.0) */
    gchar  *task_cgroup;  /* NULL unknown, "" absent (Since 0.53.0) */
    gchar  *session_dir;  /* NULL unknown, "" absent (Since 0.53.0) */
    gint    turn_facts;   /* -1 unknown, 1 known (Since 0.53.0) */
} LcDbMessage;

LcDbMessage * lc_db_message_new  (const gchar *id,
                                  const gchar *session_key,
                                  const gchar *ai_session_id,
                                  const gchar *channel,
                                  const gchar *room,
                                  const gchar *sender,
                                  const gchar *body_preview,
                                  gint64       received_at);
void          lc_db_message_free (LcDbMessage *row);

#define LC_TYPE_DB_MESSAGE (lc_db_message_get_type())
GType lc_db_message_get_type(void) G_GNUC_CONST;

/**
 * lc_db_message_copy:
 * @row: the row to copy
 *
 * Copies all fields, including independently owned strings.
 *
 * Returns: (transfer full): a deep copy of @row
 */
LcDbMessage *lc_db_message_copy(const LcDbMessage *row);


/**
 * LcDbAuditEntry:
 *
 * A row from the audit_log table.
 */
typedef struct {
    gint64  id;
    gint64  timestamp;
    gchar  *action;
    gchar  *channel;
    gchar  *room;
    gchar  *sender;
    gchar  *session_key;
    gchar  *detail;
} LcDbAuditEntry;

LcDbAuditEntry * lc_db_audit_entry_new  (gint64       id,
                                         gint64       timestamp,
                                         const gchar *action,
                                         const gchar *channel,
                                         const gchar *room,
                                         const gchar *sender,
                                         const gchar *session_key,
                                         const gchar *detail);
void             lc_db_audit_entry_free (LcDbAuditEntry *row);

#define LC_TYPE_DB_AUDIT_ENTRY (lc_db_audit_entry_get_type())
GType lc_db_audit_entry_get_type(void) G_GNUC_CONST;

/**
 * lc_db_audit_entry_copy:
 * @row: the row to copy
 *
 * Copies all fields, including independently owned strings.
 *
 * Returns: (transfer full): a deep copy of @row
 */
LcDbAuditEntry *lc_db_audit_entry_copy(const LcDbAuditEntry *row);


/**
 * LcDbSkillRun:
 *
 * A row from the skill_runs table: one record per skill activation.
 *
 * Since: 0.24.0
 */
typedef struct {
    gint64  id;
    gint64  recorded_at;
    gchar  *skill_name;
    gchar  *session_key;
    gchar  *channel;
    gchar  *room;
    gchar  *sender;
    gchar  *trigger_matched;
    gchar  *outcome;
    gchar  *detail;
} LcDbSkillRun;

LcDbSkillRun * lc_db_skill_run_new  (gint64       id,
                                     gint64       recorded_at,
                                     const gchar *skill_name,
                                     const gchar *session_key,
                                     const gchar *channel,
                                     const gchar *room,
                                     const gchar *sender,
                                     const gchar *trigger_matched,
                                     const gchar *outcome,
                                     const gchar *detail);
void           lc_db_skill_run_free (LcDbSkillRun *row);

#define LC_TYPE_DB_SKILL_RUN (lc_db_skill_run_get_type())
GType lc_db_skill_run_get_type(void) G_GNUC_CONST;

/**
 * lc_db_skill_run_copy:
 * @row: the row to copy
 *
 * Copies all fields, including independently owned strings.
 *
 * Returns: (transfer full): a deep copy of @row
 */
LcDbSkillRun *lc_db_skill_run_copy(const LcDbSkillRun *row);


/**
 * LcDbTokenUsage:
 * @cost_usd_micros: cost of the turn in millionths of a US dollar
 * @provider_session: the provider session @provider_total_micros
 *   belongs to, or %NULL (Since 0.33.0)
 * @provider_total_micros: what the provider reported its session had
 *   cost so far, or -1 when the turn was not priced by a running total
 *   (Since 0.33.0)
 *
 * A row from the token_usage table: one record per AI turn.
 *
 * Cost is stored as an integer count of micro-dollars rather than a
 * float so that SUM() aggregation is exact and identical on both
 * SQLite and PostgreSQL.
 *
 * Since: 0.24.0
 */
typedef struct {
    gint64  id;
    gint64  recorded_at;
    gchar  *session_key;
    gchar  *channel;
    gchar  *room;
    gchar  *provider;
    gchar  *model;
    gint64  input_tokens;
    gint64  output_tokens;
    gint64  cost_usd_micros;
    gchar  *provider_session;
    gint64  provider_total_micros;
} LcDbTokenUsage;

LcDbTokenUsage * lc_db_token_usage_new  (gint64       id,
                                         gint64       recorded_at,
                                         const gchar *session_key,
                                         const gchar *channel,
                                         const gchar *room,
                                         const gchar *provider,
                                         const gchar *model,
                                         gint64       input_tokens,
                                         gint64       output_tokens,
                                         gint64       cost_usd_micros);
void             lc_db_token_usage_free (LcDbTokenUsage *row);

#define LC_TYPE_DB_TOKEN_USAGE (lc_db_token_usage_get_type())
GType lc_db_token_usage_get_type(void) G_GNUC_CONST;

/**
 * lc_db_token_usage_copy:
 * @row: the row to copy
 *
 * Copies all fields, including independently owned strings.
 *
 * Returns: (transfer full): a deep copy of @row
 */
LcDbTokenUsage *lc_db_token_usage_copy(const LcDbTokenUsage *row);


/**
 * LcDbInboxItem:
 * @id: primary key, assigned on insert
 * @created_at: unix seconds when the item was filed
 * @updated_at: unix seconds of the last state or answer change
 * @session_key: (nullable): the session that filed it, or %NULL for
 *   items filed by an operator
 * @agent: (nullable): free-text label for who filed it
 * @kind: one of the %LC_INBOX_KIND_* values
 * @title: one-line summary; the only field the dashboard always shows
 * @body: (nullable): the detail
 * @state: one of the %LC_INBOX_STATE_* values
 * @priority: one of the %LC_INBOX_PRIORITY_* values
 * @due_at: unix seconds, or 0 for no due date
 * @links: (nullable): free-text related references
 * @answered_at: unix seconds an answer was recorded, or 0
 * @answer: (nullable): the human's reply, for @kind = question
 *
 * A row from the inbox_items table.
 *
 * The inbox exists because a chat room is a bad place to leave anything
 * that has to outlive the conversation.  An agent files a question here
 * and keeps working; the answer is read on some later turn.  That is
 * what makes asking a human non-blocking rather than a stall.
 *
 * Since: 0.25.0
 */
struct _LcDbInboxItem {
    gint64  id;
    gint64  created_at;
    gint64  updated_at;
    gchar  *session_key;
    gchar  *agent;
    gchar  *kind;
    gchar  *title;
    gchar  *body;
    gchar  *state;
    gchar  *priority;
    gint64  due_at;
    gchar  *links;
    gint64  answered_at;
    gchar  *answer;
};

LcDbInboxItem * lc_db_inbox_item_new  (gint64       id,
                                       gint64       created_at,
                                       gint64       updated_at,
                                       const gchar *session_key,
                                       const gchar *agent,
                                       const gchar *kind,
                                       const gchar *title,
                                       const gchar *body,
                                       const gchar *state,
                                       const gchar *priority,
                                       gint64       due_at,
                                       const gchar *links,
                                       gint64       answered_at,
                                       const gchar *answer);
void            lc_db_inbox_item_free (LcDbInboxItem *row);

#define LC_TYPE_DB_INBOX_ITEM (lc_db_inbox_item_get_type())
GType lc_db_inbox_item_get_type(void) G_GNUC_CONST;

/**
 * lc_db_inbox_item_copy:
 * @row: the row to copy
 *
 * Copies all fields, including independently owned strings.
 *
 * Returns: (transfer full): a deep copy of @row
 */
LcDbInboxItem *lc_db_inbox_item_copy(const LcDbInboxItem *row);


G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcDbInboxItem, lc_db_inbox_item_free)

/* ---- Inbox vocabularies (Since 0.25.0) ---- */

#define LC_INBOX_KIND_NOTE            "note"
#define LC_INBOX_KIND_ISSUE           "issue"
#define LC_INBOX_KIND_QUESTION        "question"
#define LC_INBOX_KIND_ARTIFACT        "artifact"
#define LC_INBOX_KIND_DECISION_NEEDED "decision-needed"

#define LC_INBOX_STATE_NEW            "new"
#define LC_INBOX_STATE_ACK            "ack"
#define LC_INBOX_STATE_DONE           "done"
#define LC_INBOX_STATE_DISMISSED      "dismissed"

#define LC_INBOX_PRIORITY_LOW         "low"
#define LC_INBOX_PRIORITY_NORMAL      "normal"
#define LC_INBOX_PRIORITY_HIGH        "high"
#define LC_INBOX_PRIORITY_URGENT      "urgent"

/**
 * lc_inbox_kind_is_valid:
 * @kind: (nullable): a candidate kind
 *
 * These vocabularies are enforced in one place rather than as database
 * constraints, so sqlite and Postgres cannot disagree about what is
 * accepted and the rejection message is the same on both.
 *
 * Returns: %TRUE if @kind is one of the %LC_INBOX_KIND_* values
 *
 * Since: 0.25.0
 */
gboolean lc_inbox_kind_is_valid     (const gchar *kind);

/**
 * lc_inbox_state_is_valid:
 * @state: (nullable): a candidate state
 *
 * Returns: %TRUE if @state is one of the %LC_INBOX_STATE_* values
 *
 * Since: 0.25.0
 */
gboolean lc_inbox_state_is_valid    (const gchar *state);

/**
 * lc_inbox_priority_is_valid:
 * @priority: (nullable): a candidate priority
 *
 * Returns: %TRUE if @priority is one of the %LC_INBOX_PRIORITY_* values
 *
 * Since: 0.25.0
 */
gboolean lc_inbox_priority_is_valid (const gchar *priority);

/**
 * lc_inbox_kinds:
 * @out_n: (out) (optional): number of entries
 *
 * Returns: (transfer none) (array length=out_n): every valid kind
 *
 * Since: 0.25.0
 */
const gchar * const * lc_inbox_kinds      (gsize *out_n);

/**
 * lc_inbox_states:
 * @out_n: (out) (optional): number of entries
 *
 * Returns: (transfer none) (array length=out_n): every valid state
 *
 * Since: 0.25.0
 */
const gchar * const * lc_inbox_states     (gsize *out_n);

/**
 * lc_inbox_priorities:
 * @out_n: (out) (optional): number of entries
 *
 * Returns: (transfer none) (array length=out_n): every valid priority
 *
 * Since: 0.25.0
 */
const gchar * const * lc_inbox_priorities (gsize *out_n);

G_END_DECLS
