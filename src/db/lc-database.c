/*
 * lc-database.c - Abstract database interface
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "lc-database-private.h"
#include <string.h>

static void
lc_database_default_init(LcDatabaseInterface *iface)
{
    (void)iface;
}

G_DEFINE_INTERFACE(LcDatabase, lc_database, G_TYPE_OBJECT)

/* ================================================================= */
/* Convenience wrappers                                               */
/* ================================================================= */

gboolean
lc_database_open(
    LcDatabase  *self,
    const gchar *path,
    GError     **error
){
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), FALSE);
    g_return_val_if_fail(path != NULL, FALSE);

    iface = LC_DATABASE_GET_IFACE(self);
    g_return_val_if_fail(iface->open != NULL, FALSE);

    return iface->open(self, path, error);
}

void
lc_database_close(LcDatabase *self)
{
    LcDatabaseInterface *iface;

    g_return_if_fail(LC_IS_DATABASE(self));

    iface = LC_DATABASE_GET_IFACE(self);
    if (iface->close != NULL)
        iface->close(self);
}

gboolean
lc_database_is_open(LcDatabase *self)
{
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), FALSE);

    iface = LC_DATABASE_GET_IFACE(self);
    if (iface->is_open == NULL)
        return FALSE;

    return iface->is_open(self);
}

gboolean
lc_database_exec(
    LcDatabase  *self,
    const gchar *sql,
    GError     **error
){
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), FALSE);
    g_return_val_if_fail(sql != NULL, FALSE);

    iface = LC_DATABASE_GET_IFACE(self);
    g_return_val_if_fail(iface->exec != NULL, FALSE);

    return iface->exec(self, sql, error);
}

/* ---- sessions ---- */

gboolean
lc_database_save_session(
    LcDatabase  *self,
    const gchar *session_key,
    const gchar *ai_session_id,
    const gchar *sender,
    const gchar *channel,
    const gchar *room,
    const gchar *prompt_preview,
    gint64       created_at,
    GError     **error
){
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), FALSE);

    iface = LC_DATABASE_GET_IFACE(self);
    g_return_val_if_fail(iface->save_session != NULL, FALSE);

    return iface->save_session(self, session_key, ai_session_id,
                               sender, channel, room, prompt_preview,
                               created_at, error);
}

GPtrArray *
lc_database_load_sessions(LcDatabase *self, GError **error)
{
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), NULL);

    iface = LC_DATABASE_GET_IFACE(self);
    g_return_val_if_fail(iface->load_sessions != NULL, NULL);

    return iface->load_sessions(self, error);
}

gboolean
lc_database_remove_session(
    LcDatabase  *self,
    const gchar *session_key,
    GError     **error
){
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), FALSE);

    iface = LC_DATABASE_GET_IFACE(self);
    g_return_val_if_fail(iface->remove_session != NULL, FALSE);

    return iface->remove_session(self, session_key, error);
}

/*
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
gboolean
lc_database_set_session_last_activity(
    LcDatabase  *self,
    const gchar *session_key,
    gint64       last_activity,
    GError     **error
){
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), FALSE);
    g_return_val_if_fail(session_key != NULL, FALSE);

    iface = LC_DATABASE_GET_IFACE(self);
    g_return_val_if_fail(iface->set_session_last_activity != NULL, FALSE);

    return iface->set_session_last_activity(self, session_key,
                                            last_activity, error);
}

/*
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
 * See the header. A write applies only when @generation is newer than
 * the row already stored, so a worker holding an older snapshot cannot
 * mark a closed session active again. A backend with no generation
 * vfunc falls back to save_session(), which does not compare
 * generations, and then the activity clock when that vfunc exists.
 *
 * Returns: %TRUE if the statement succeeded, including when the row was
 * left unchanged because a newer generation was already stored
 *
 * Since: 0.30.14
 */
gboolean
lc_database_save_session_generation(
    LcDatabase  *self,
    const gchar *session_key,
    const gchar *ai_session_id,
    const gchar *sender,
    const gchar *channel,
    const gchar *room,
    const gchar *prompt_preview,
    gint64       created_at,
    gint64       last_activity,
    gint64       generation,
    GError     **error
){
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), FALSE);
    g_return_val_if_fail(session_key != NULL, FALSE);

    iface = LC_DATABASE_GET_IFACE(self);
    if (iface->save_session_generation != NULL) {
        return iface->save_session_generation(self, session_key,
                                              ai_session_id, sender,
                                              channel, room, prompt_preview,
                                              created_at, last_activity,
                                              generation, error);
    }

    /*
     * Pre-0.30.14 backend.  No generation compare.  Missing both
     * vfuncs is an error, not a critical.
     */
    if (iface->save_session == NULL) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "Database implements neither save_session_generation "
                    "nor save_session");
        return FALSE;
    }

    if (!iface->save_session(self, session_key, ai_session_id,
                             sender, channel, room, prompt_preview,
                             created_at, error))
        return FALSE;

    if (last_activity > 0 && iface->set_session_last_activity != NULL) {
        if (!iface->set_session_last_activity(self, session_key,
                                              last_activity, error))
            return FALSE;
    }

    return TRUE;
}

gboolean
lc_database_set_session_logins(
    LcDatabase  *self,
    const gchar *session_key,
    const gchar *ai_session_id,
    const gchar *ai_logins,
    GError     **error
){
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), FALSE);
    g_return_val_if_fail(session_key != NULL, FALSE);
    g_return_val_if_fail(ai_session_id != NULL, FALSE);

    iface = LC_DATABASE_GET_IFACE(self);
    if (iface->set_session_logins == NULL)
        return TRUE;
    return iface->set_session_logins(self, session_key, ai_session_id,
                                     ai_logins, error);
}

/*
 * lc_database_deactivate_session_generation:
 * @self: the database
 * @session_key: the session key
 * @generation: the persist generation of this deactivation
 * @error: (nullable): return location for a #GError
 *
 * See the header. The row stays, inactive, at @generation. An older
 * save does not set it active. A backend with no generation vfunc
 * uses remove_session(), which does not store @generation.
 *
 * Returns: %TRUE if the statement succeeded
 *
 * Since: 0.30.14
 */
gboolean
lc_database_deactivate_session_generation(
    LcDatabase  *self,
    const gchar *session_key,
    gint64       generation,
    GError     **error
){
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), FALSE);
    g_return_val_if_fail(session_key != NULL, FALSE);

    iface = LC_DATABASE_GET_IFACE(self);
    if (iface->deactivate_session_generation != NULL) {
        return iface->deactivate_session_generation(self, session_key,
                                                    generation, error);
    }

    if (iface->remove_session == NULL) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "Database implements neither "
                    "deactivate_session_generation nor remove_session");
        return FALSE;
    }

    return iface->remove_session(self, session_key, error);
}

/*
 * lc_database_drop_session_generation:
 * @self: the database
 * @session_key: the session key
 * @generation: the persist generation of this drop
 * @existed: (out) (optional): whether an active row was there to drop
 * @error: (nullable): return location for a #GError
 *
 * See the header.  The fallback for a backend that predates the vfunc
 * is the deactivation: not resumable, though not scrubbed either.
 *
 * Returns: %TRUE if the statements succeeded
 *
 * Since: 0.30.18
 */
gboolean
lc_database_drop_session_generation(
    LcDatabase  *self,
    const gchar *session_key,
    gint64       generation,
    gboolean    *existed,
    GError     **error
){
    LcDatabaseInterface *iface;
    gboolean             found = FALSE;
    gboolean             ok;

    g_return_val_if_fail(LC_IS_DATABASE(self), FALSE);
    g_return_val_if_fail(session_key != NULL, FALSE);

    iface = LC_DATABASE_GET_IFACE(self);
    if (iface->drop_session_generation != NULL)
        ok = iface->drop_session_generation(self, session_key, generation,
                                            &found, error);
    else
        ok = lc_database_deactivate_session_generation(self, session_key,
                                                       generation, error);

    if (existed != NULL)
        *existed = ok && found;

    return ok;
}

/*
 * lc_database_add_turn_record:
 *
 * See the header.  @keep 0 writes nothing: the bound is the whole of
 * what the session keeps, so a bound of none is a record of none.
 *
 * Since: 0.31.0
 */
gboolean
lc_database_add_turn_record(
    LcDatabase  *self,
    const gchar *session_key,
    const gchar *login,
    const gchar *message_id,
    const gchar *cli_session_id,
    gint64       recorded_at,
    guint        keep,
    GError     **error
){
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), FALSE);
    g_return_val_if_fail(session_key != NULL, FALSE);
    g_return_val_if_fail(login != NULL, FALSE);
    g_return_val_if_fail(message_id != NULL, FALSE);
    g_return_val_if_fail(cli_session_id != NULL, FALSE);

    iface = LC_DATABASE_GET_IFACE(self);
    if (iface->add_turn_record == NULL || keep == 0)
        return TRUE;

    return iface->add_turn_record(self, session_key, login, message_id,
                                  cli_session_id, recorded_at, keep, error);
}

/*
 * lc_database_get_turn_record:
 *
 * See the header.  The out values are cleared first, so a caller sees
 * NULL rather than whatever it left there when nothing is found.
 *
 * Since: 0.31.0
 */
gboolean
lc_database_get_turn_record(
    LcDatabase  *self,
    const gchar *session_key,
    const gchar *message_id,
    gboolean    *found,
    gchar      **login,
    gchar      **cli_session_id,
    gint64      *recorded_at,
    GError     **error
){
    LcDatabaseInterface *iface;
    g_autofree gchar    *got_login = NULL;
    g_autofree gchar    *got_sid = NULL;
    gint64               got_at = 0;
    gboolean             got = FALSE;

    g_return_val_if_fail(LC_IS_DATABASE(self), FALSE);
    g_return_val_if_fail(session_key != NULL, FALSE);
    g_return_val_if_fail(message_id != NULL, FALSE);
    g_return_val_if_fail(found != NULL, FALSE);

    *found = FALSE;
    if (login != NULL)
        *login = NULL;
    if (cli_session_id != NULL)
        *cli_session_id = NULL;
    if (recorded_at != NULL)
        *recorded_at = 0;

    iface = LC_DATABASE_GET_IFACE(self);
    if (iface->get_turn_record == NULL)
        return TRUE;

    if (!iface->get_turn_record(self, session_key, message_id, &got,
                                &got_login, &got_sid, &got_at, error))
        return FALSE;

    *found = got;
    if (login != NULL)
        *login = g_steal_pointer(&got_login);
    if (cli_session_id != NULL)
        *cli_session_id = g_steal_pointer(&got_sid);
    if (recorded_at != NULL)
        *recorded_at = got_at;

    return TRUE;
}

/*
 * lc_database_persist_generation_floor:
 * @self: the database
 * @generation: (out): the highest generation already stored
 * @error: (nullable): return location for a #GError
 *
 * See the header. A backend with no vfunc reports a floor of 0.
 *
 * Returns: %TRUE if the query succeeded
 *
 * Since: 0.30.14
 */
gboolean
lc_database_persist_generation_floor(
    LcDatabase *self,
    gint64     *generation,
    GError    **error
){
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), FALSE);
    g_return_val_if_fail(generation != NULL, FALSE);

    iface = LC_DATABASE_GET_IFACE(self);
    if (iface->persist_generation_floor == NULL) {
        *generation = 0;
        return TRUE;
    }

    return iface->persist_generation_floor(self, generation, error);
}

/*
 * lc_database_replace_archived_generation:
 * @self: the database
 * @rows: (nullable) (element-type LcDbArchivedSession) (transfer none): the archive to store
 * @generation: the persist generation of this archive
 * @error: (nullable): return location for a #GError
 *
 * See the header. An older snapshot does not delete a newer archive.
 * A backend with no generation vfunc deletes and reinserts with no
 * generation check and no transaction.
 *
 * Returns: %TRUE if the statement succeeded
 *
 * Since: 0.30.14
 */
gboolean
lc_database_replace_archived_generation(
    LcDatabase *self,
    GPtrArray  *rows,
    gint64      generation,
    GError    **error
){
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), FALSE);

    iface = LC_DATABASE_GET_IFACE(self);
    if (iface->replace_archived_generation != NULL) {
        return iface->replace_archived_generation(self, rows, generation,
                                                  error);
    }

    if (iface->exec == NULL || iface->save_archived_session == NULL) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "Database implements neither "
                    "replace_archived_generation nor exec and "
                    "save_archived_session");
        return FALSE;
    }

    if (!iface->exec(self, "DELETE FROM archived_sessions", error))
        return FALSE;

    if (rows != NULL) {
        guint i;

        for (i = 0; i < rows->len; i++) {
            LcDbArchivedSession *row;

            row = (LcDbArchivedSession *)g_ptr_array_index(rows, i);
            if (row == NULL)
                continue;
            if (!iface->save_archived_session(self, row->key,
                                              row->ai_session_id,
                                              row->prompt_preview,
                                              row->created_at,
                                              row->closed_at, error))
                return FALSE;
        }
    }

    return TRUE;
}

/* ---- archived sessions ---- */

gboolean
lc_database_save_archived_session(
    LcDatabase  *self,
    const gchar *key,
    const gchar *ai_session_id,
    const gchar *prompt_preview,
    gint64       created_at,
    gint64       closed_at,
    GError     **error
){
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), FALSE);

    iface = LC_DATABASE_GET_IFACE(self);
    g_return_val_if_fail(iface->save_archived_session != NULL, FALSE);

    return iface->save_archived_session(self, key, ai_session_id,
                                        prompt_preview, created_at,
                                        closed_at, error);
}

GPtrArray *
lc_database_load_archived_sessions(LcDatabase *self, GError **error)
{
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), NULL);

    iface = LC_DATABASE_GET_IFACE(self);
    g_return_val_if_fail(iface->load_archived_sessions != NULL, NULL);

    return iface->load_archived_sessions(self, error);
}

gboolean
lc_database_remove_archived_session(
    LcDatabase  *self,
    const gchar *ai_session_id,
    GError     **error
){
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), FALSE);

    iface = LC_DATABASE_GET_IFACE(self);
    g_return_val_if_fail(iface->remove_archived_session != NULL, FALSE);

    return iface->remove_archived_session(self, ai_session_id, error);
}

/* ---- messages ---- */

gboolean
lc_database_save_message(
    LcDatabase  *self,
    const gchar *id,
    const gchar *session_key,
    const gchar *ai_session_id,
    const gchar *channel,
    const gchar *room,
    const gchar *sender,
    const gchar *body_preview,
    gint64       received_at,
    GError     **error
){
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), FALSE);

    iface = LC_DATABASE_GET_IFACE(self);
    g_return_val_if_fail(iface->save_message != NULL, FALSE);

    return iface->save_message(self, id, session_key, ai_session_id,
                               channel, room, sender, body_preview,
                               received_at, error);
}

GPtrArray *
lc_database_load_messages(LcDatabase *self, GError **error)
{
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), NULL);

    iface = LC_DATABASE_GET_IFACE(self);
    g_return_val_if_fail(iface->load_messages != NULL, NULL);

    return iface->load_messages(self, error);
}

gboolean
lc_database_remove_message(
    LcDatabase  *self,
    const gchar *id,
    GError     **error
){
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), FALSE);

    iface = LC_DATABASE_GET_IFACE(self);
    g_return_val_if_fail(iface->remove_message != NULL, FALSE);

    return iface->remove_message(self, id, error);
}

guint
lc_database_load_next_seq(LcDatabase *self)
{
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), 1);

    iface = LC_DATABASE_GET_IFACE(self);
    if (iface->load_next_seq == NULL)
        return 1;

    return iface->load_next_seq(self);
}

gboolean
lc_database_save_next_seq(
    LcDatabase *self,
    guint       seq,
    GError    **error
){
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), FALSE);

    iface = LC_DATABASE_GET_IFACE(self);
    g_return_val_if_fail(iface->save_next_seq != NULL, FALSE);

    return iface->save_next_seq(self, seq, error);
}

gboolean
lc_database_save_message_resume(
    LcDatabase  *self,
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
    GError     **error
){
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), FALSE);

    iface = LC_DATABASE_GET_IFACE(self);
    /*
     * An out-of-tree backend that has not grown the slot keeps the older
     * save.  That leaves the new columns unknown, and a resume then asks
     * the room to send the message again rather than inventing it.
     */
    if (iface->save_message_resume == NULL)
        return lc_database_save_message(self, id, session_key, ai_session_id,
                                        channel, room, sender, body_preview,
                                        received_at, error);

    return iface->save_message_resume(self, id, session_key, ai_session_id,
                                      channel, room, sender, body_preview,
                                      received_at, body, body_kept,
                                      turn_started, error);
}

gboolean
lc_database_mark_message_started(
    LcDatabase  *self,
    const gchar *id,
    GError     **error
){
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), FALSE);
    g_return_val_if_fail(id != NULL, FALSE);

    iface = LC_DATABASE_GET_IFACE(self);
    if (iface->mark_message_started == NULL) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_UNSUPPORTED,
                            "this database cannot record that a turn started");
        return FALSE;
    }

    return iface->mark_message_started(self, id, error);
}

gchar *
lc_database_meta_get(
    LcDatabase  *self,
    const gchar *key,
    GError     **error
){
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), NULL);
    g_return_val_if_fail(key != NULL, NULL);

    iface = LC_DATABASE_GET_IFACE(self);
    if (iface->meta_get == NULL) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_UNSUPPORTED,
                            "this database has no metadata table");
        return NULL;
    }

    return iface->meta_get(self, key, error);
}

gboolean
lc_database_meta_set(
    LcDatabase  *self,
    const gchar *key,
    const gchar *value,
    GError     **error
){
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), FALSE);
    g_return_val_if_fail(key != NULL && value != NULL, FALSE);

    iface = LC_DATABASE_GET_IFACE(self);
    if (iface->meta_set == NULL) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_UNSUPPORTED,
                            "this database has no metadata table");
        return FALSE;
    }

    return iface->meta_set(self, key, value, error);
}

gboolean
lc_database_was_created(LcDatabase *self)
{
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), FALSE);

    iface = LC_DATABASE_GET_IFACE(self);
    if (iface->was_created == NULL)
        return FALSE;

    return iface->was_created(self);
}

gboolean
lc_database_save_message_turn(
    LcDatabase  *self,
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
    GError     **error
){
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), FALSE);

    iface = LC_DATABASE_GET_IFACE(self);
    /*
     * An out-of-tree backend that has not grown the slot keeps the
     * resume save.  That leaves the facts unknown, and a resume then
     * asks the room rather than inventing a trusted turn.
     */
    if (iface->save_message_turn == NULL)
        return lc_database_save_message_resume(self, id, session_key,
                                               ai_session_id, channel, room,
                                               sender, body_preview,
                                               received_at, body, body_kept,
                                               turn_started, error);

    return iface->save_message_turn(self, id, session_key, ai_session_id,
                                    channel, room, sender, body_preview,
                                    received_at, body, body_kept,
                                    turn_started, relayed, message_id,
                                    thread_id, task_id, task_cgroup,
                                    session_dir, turn_facts, error);
}

/* ---- audit ---- */

gboolean
lc_database_add_audit_entry(
    LcDatabase  *self,
    const gchar *action,
    const gchar *channel,
    const gchar *room,
    const gchar *sender,
    const gchar *session_key,
    const gchar *detail,
    GError     **error
){
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), FALSE);

    iface = LC_DATABASE_GET_IFACE(self);
    g_return_val_if_fail(iface->add_audit_entry != NULL, FALSE);

    return iface->add_audit_entry(self, action, channel, room,
                                  sender, session_key, detail, error);
}

GPtrArray *
lc_database_query_audit(
    LcDatabase  *self,
    const gchar *action,
    const gchar *channel,
    const gchar *sender,
    gint64       since,
    gint         limit,
    GError     **error
){
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), NULL);

    iface = LC_DATABASE_GET_IFACE(self);
    g_return_val_if_fail(iface->query_audit != NULL, NULL);

    return iface->query_audit(self, action, channel, sender,
                              since, limit, error);
}

/* ================================================================= */
/* Row type constructors / destructors                                */
/* ================================================================= */

gchar *
lc_stored_session_id(const gchar *what, const gchar *id)
{
    if (id == NULL || id[0] == '\0' || ai_cli_session_id_is_text(id))
        return g_strdup(id);
    g_warning("Session '%s': the stored AI session id is not one and was "
              "dropped; the conversation starts fresh",
              what != NULL ? what : "(none)");
    return NULL;
}

LcDbSession *
lc_db_session_new(
    const gchar *session_key,
    const gchar *ai_session_id,
    const gchar *sender,
    const gchar *channel,
    const gchar *room,
    const gchar *prompt_preview,
    gint64       created_at
){
    LcDbSession *row;

    row = g_slice_new0(LcDbSession);
    row->session_key    = g_strdup(session_key);
    row->ai_session_id  = lc_stored_session_id(session_key, ai_session_id);
    row->sender         = g_strdup(sender);
    row->channel        = g_strdup(channel);
    row->room           = g_strdup(room);
    row->prompt_preview = g_strdup(prompt_preview);
    row->created_at     = created_at;

    return row;
}

void
lc_db_session_free(LcDbSession *row)
{
    if (row == NULL)
        return;

    g_free(row->session_key);
    g_free(row->ai_session_id);
    g_free(row->sender);
    g_free(row->channel);
    g_free(row->room);
    g_free(row->prompt_preview);
    g_free(row->ai_logins);
    g_slice_free(LcDbSession, row);
}

LcDbArchivedSession *
lc_db_archived_session_new(
    const gchar *key,
    const gchar *ai_session_id,
    const gchar *prompt_preview,
    gint64       created_at,
    gint64       closed_at
){
    LcDbArchivedSession *row;

    row = g_slice_new0(LcDbArchivedSession);
    row->key            = g_strdup(key);
    row->ai_session_id  = lc_stored_session_id(key, ai_session_id);
    row->prompt_preview = g_strdup(prompt_preview);
    row->created_at     = created_at;
    row->closed_at      = closed_at;

    return row;
}

void
lc_db_archived_session_free(LcDbArchivedSession *row)
{
    if (row == NULL)
        return;

    g_free(row->key);
    g_free(row->ai_session_id);
    g_free(row->prompt_preview);
    g_free(row->ai_logins);
    g_slice_free(LcDbArchivedSession, row);
}

LcDbMessage *
lc_db_message_new(
    const gchar *id,
    const gchar *session_key,
    const gchar *ai_session_id,
    const gchar *channel,
    const gchar *room,
    const gchar *sender,
    const gchar *body_preview,
    gint64       received_at
){
    LcDbMessage *row;

    row = g_slice_new0(LcDbMessage);
    row->id             = g_strdup(id);
    row->session_key    = g_strdup(session_key);
    row->ai_session_id  = lc_stored_session_id(session_key, ai_session_id);
    row->channel        = g_strdup(channel);
    row->room           = g_strdup(room);
    row->sender         = g_strdup(sender);
    row->body_preview   = g_strdup(body_preview);
    row->received_at    = received_at;
    /* 0 would mean "known, and no".  A fresh row has not been told. */
    row->body_kept      = -1;
    row->turn_started   = -1;
    row->relayed        = -1;
    row->turn_facts     = -1;

    return row;
}

void
lc_db_message_free(LcDbMessage *row)
{
    if (row == NULL)
        return;

    g_free(row->id);
    g_free(row->session_key);
    g_free(row->ai_session_id);
    g_free(row->channel);
    g_free(row->room);
    g_free(row->sender);
    g_free(row->body_preview);
    g_free(row->body);
    g_free(row->message_id);
    g_free(row->thread_id);
    g_free(row->task_id);
    g_free(row->task_cgroup);
    g_free(row->session_dir);
    g_slice_free(LcDbMessage, row);
}

LcDbAuditEntry *
lc_db_audit_entry_new(
    gint64       id,
    gint64       timestamp,
    const gchar *action,
    const gchar *channel,
    const gchar *room,
    const gchar *sender,
    const gchar *session_key,
    const gchar *detail
){
    LcDbAuditEntry *row;

    row = g_slice_new0(LcDbAuditEntry);
    row->id          = id;
    row->timestamp   = timestamp;
    row->action      = g_strdup(action);
    row->channel     = g_strdup(channel);
    row->room        = g_strdup(room);
    row->sender      = g_strdup(sender);
    row->session_key = g_strdup(session_key);
    row->detail      = g_strdup(detail);

    return row;
}

void
lc_db_audit_entry_free(LcDbAuditEntry *row)
{
    if (row == NULL)
        return;

    g_free(row->action);
    g_free(row->channel);
    g_free(row->room);
    g_free(row->sender);
    g_free(row->session_key);
    g_free(row->detail);
    g_slice_free(LcDbAuditEntry, row);
}

/* ------------------------------------------------------------------ */
/* Skill runs (Since 0.24.0)                                           */
/* ------------------------------------------------------------------ */

gboolean
lc_database_add_skill_run(
    LcDatabase  *self,
    const gchar *skill_name,
    const gchar *session_key,
    const gchar *channel,
    const gchar *room,
    const gchar *sender,
    const gchar *trigger_matched,
    const gchar *outcome,
    const gchar *detail,
    gint64       recorded_at,
    GError     **error
){
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), FALSE);

    iface = LC_DATABASE_GET_IFACE(self);
    g_return_val_if_fail(iface->add_skill_run != NULL, FALSE);

    return iface->add_skill_run(self, skill_name, session_key, channel,
                                room, sender, trigger_matched, outcome,
                                detail, recorded_at, error);
}

GPtrArray *
lc_database_query_skill_runs(
    LcDatabase  *self,
    const gchar *skill_name,
    const gchar *outcome,
    gint64       since,
    gint         limit,
    GError     **error
){
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), NULL);

    iface = LC_DATABASE_GET_IFACE(self);
    g_return_val_if_fail(iface->query_skill_runs != NULL, NULL);

    return iface->query_skill_runs(self, skill_name, outcome,
                                   since, limit, error);
}

LcDbSkillRun *
lc_db_skill_run_new(
    gint64       id,
    gint64       recorded_at,
    const gchar *skill_name,
    const gchar *session_key,
    const gchar *channel,
    const gchar *room,
    const gchar *sender,
    const gchar *trigger_matched,
    const gchar *outcome,
    const gchar *detail
){
    LcDbSkillRun *row;

    row = g_slice_new0(LcDbSkillRun);
    row->id              = id;
    row->recorded_at     = recorded_at;
    row->skill_name      = g_strdup(skill_name);
    row->session_key     = g_strdup(session_key);
    row->channel         = g_strdup(channel);
    row->room            = g_strdup(room);
    row->sender          = g_strdup(sender);
    row->trigger_matched = g_strdup(trigger_matched);
    row->outcome         = g_strdup(outcome);
    row->detail          = g_strdup(detail);

    return row;
}

void
lc_db_skill_run_free(LcDbSkillRun *row)
{
    if (row == NULL)
        return;

    g_free(row->skill_name);
    g_free(row->session_key);
    g_free(row->channel);
    g_free(row->room);
    g_free(row->sender);
    g_free(row->trigger_matched);
    g_free(row->outcome);
    g_free(row->detail);
    g_slice_free(LcDbSkillRun, row);
}

/* ------------------------------------------------------------------ */
/* Token usage (Since 0.24.0)                                          */
/* ------------------------------------------------------------------ */

gboolean
lc_database_add_token_usage(
    LcDatabase  *self,
    const gchar *session_key,
    const gchar *channel,
    const gchar *room,
    const gchar *provider,
    const gchar *model,
    gint64       input_tokens,
    gint64       output_tokens,
    gint64       cost_usd_micros,
    gint64       recorded_at,
    GError     **error
){
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), FALSE);

    iface = LC_DATABASE_GET_IFACE(self);
    g_return_val_if_fail(iface->add_token_usage != NULL, FALSE);

    return iface->add_token_usage(self, session_key, channel, room,
                                  provider, model, input_tokens,
                                  output_tokens, cost_usd_micros,
                                  recorded_at, error);
}

GPtrArray *
lc_database_query_token_usage(
    LcDatabase  *self,
    const gchar *model,
    const gchar *channel,
    gint64       since,
    gint         limit,
    GError     **error
){
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), NULL);

    iface = LC_DATABASE_GET_IFACE(self);
    g_return_val_if_fail(iface->query_token_usage != NULL, NULL);

    return iface->query_token_usage(self, model, channel,
                                    since, limit, error);
}

GPtrArray *
lc_database_sum_token_usage(
    LcDatabase  *self,
    GError     **error
){
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), NULL);

    iface = LC_DATABASE_GET_IFACE(self);
    g_return_val_if_fail(iface->sum_token_usage != NULL, NULL);

    return iface->sum_token_usage(self, error);
}

gboolean
lc_database_count_rows(
    LcDatabase  *self,
    gint64      *messages,
    gint64      *audit_entries,
    GError     **error
){
    LcDatabaseInterface *iface;
    gint64 stored = 0;
    gint64 audited = 0;

    g_return_val_if_fail(LC_IS_DATABASE(self), FALSE);

    iface = LC_DATABASE_GET_IFACE(self);
    g_return_val_if_fail(iface->count_rows != NULL, FALSE);

    if (!iface->count_rows(self, &stored, &audited, error))
        return FALSE;
    if (messages != NULL)
        *messages = stored;
    if (audit_entries != NULL)
        *audit_entries = audited;
    return TRUE;
}

gboolean
lc_database_add_token_usage_total(
    LcDatabase  *self,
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
    GError     **error
){
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), FALSE);
    g_return_val_if_fail(provider_total_micros >= 0, FALSE);

    iface = LC_DATABASE_GET_IFACE(self);
    g_return_val_if_fail(iface->add_token_usage_total != NULL, FALSE);

    return iface->add_token_usage_total(self, session_key, channel, room,
                                        provider, model, input_tokens,
                                        output_tokens, provider_session,
                                        provider_total_micros, recorded_at,
                                        error);
}

gint64
lc_db_token_usage_step(gint64 previous_total, gint64 total)
{
    if (previous_total < 0 || total < previous_total)
        return total;

    return total - previous_total;
}

static gboolean
token_usage_holds_cli_total(
    LcModelPriceTable    *prices,
    const LcDbTokenUsage *row
){
    gint64 estimate;

    if (g_strcmp0(row->provider, "claude-code") != 0 ||
        row->session_key == NULL || row->cost_usd_micros <= 0)
        return FALSE;

    estimate = lc_model_price_table_cost_micros(prices, row->model,
                                                row->input_tokens,
                                                row->output_tokens);
    return row->cost_usd_micros != estimate;
}

/*
 * The prices the old rows were estimated with.  A row is known for an
 * estimate by its cost matching the table, and these names have changed
 * price since (VENTURE #930): with today's, every old estimate reads as
 * a provider's running total and is restated as one.
 */
static LcModelPriceTable *
token_usage_legacy_prices(void)
{
    LcModelPriceTable *prices = lc_model_price_table_new();

    lc_model_price_table_set(prices, "fable",           10.0, 50.0, FALSE);
    lc_model_price_table_set(prices, "opus",             5.0, 25.0, FALSE);
    lc_model_price_table_set(prices, "sonnet",           3.0, 15.0, FALSE);
    lc_model_price_table_set(prices, "haiku",            1.0,  5.0, FALSE);
    lc_model_price_table_set(prices, "claude-sonnet-5",  3.0, 15.0, FALSE);

    return prices;
}

void
lc_db_token_usage_restate_totals(
    GPtrArray  *rows,
    GHashTable *cli_sessions
){
    g_autoptr(LcModelPriceTable) prices = token_usage_legacy_prices();
    g_autoptr(GHashTable) last = g_hash_table_new(g_str_hash, g_str_equal);
    GHashTableIter iter;
    gpointer       key;
    gpointer       value;
    guint          i;

    for (i = 0; i < rows->len; i++) {
        LcDbTokenUsage *row = g_ptr_array_index(rows, i);
        LcDbTokenUsage *previous;
        gint64          total = row->cost_usd_micros;

        if (!token_usage_holds_cli_total(prices, row))
            continue;

        previous = g_hash_table_lookup(last, row->session_key);
        row->cost_usd_micros = lc_db_token_usage_step(
            previous != NULL ? previous->provider_total_micros : -1, total);
        row->provider_total_micros = total;
        g_hash_table_insert(last, row->session_key, row);
    }

    g_hash_table_iter_init(&iter, last);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        LcDbTokenUsage *row = value;

        row->provider_session =
            g_strdup(g_hash_table_lookup(cli_sessions, key));
    }
}

LcDbTokenUsage *
lc_db_token_usage_new(
    gint64       id,
    gint64       recorded_at,
    const gchar *session_key,
    const gchar *channel,
    const gchar *room,
    const gchar *provider,
    const gchar *model,
    gint64       input_tokens,
    gint64       output_tokens,
    gint64       cost_usd_micros
){
    LcDbTokenUsage *row;

    row = g_slice_new0(LcDbTokenUsage);
    row->id              = id;
    row->recorded_at     = recorded_at;
    row->session_key     = g_strdup(session_key);
    row->channel         = g_strdup(channel);
    row->room            = g_strdup(room);
    row->provider        = g_strdup(provider);
    row->model           = g_strdup(model);
    row->input_tokens    = input_tokens;
    row->output_tokens   = output_tokens;
    row->cost_usd_micros = cost_usd_micros;
    row->provider_total_micros = -1;

    return row;
}

void
lc_db_token_usage_free(LcDbTokenUsage *row)
{
    if (row == NULL)
        return;

    g_free(row->session_key);
    g_free(row->channel);
    g_free(row->room);
    g_free(row->provider);
    g_free(row->model);
    g_free(row->provider_session);
    g_slice_free(LcDbTokenUsage, row);
}

/* ================================================================= */
/* Inbox (Since 0.25.0)                                               */
/* ================================================================= */

gint64
lc_database_add_inbox_item(
    LcDatabase  *self,
    const gchar *session_key,
    const gchar *agent,
    const gchar *kind,
    const gchar *title,
    const gchar *body,
    const gchar *priority,
    gint64       due_at,
    const gchar *links,
    gint64       created_at,
    GError     **error
){
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), 0);

    iface = LC_DATABASE_GET_IFACE(self);
    g_return_val_if_fail(iface->add_inbox_item != NULL, 0);

    return iface->add_inbox_item(self, session_key, agent, kind, title,
                                 body, priority, due_at, links,
                                 created_at, error);
}

GPtrArray *
lc_database_query_inbox_items(
    LcDatabase  *self,
    const gchar *state,
    const gchar *kind,
    const gchar *session_key,
    gint64       since,
    gint         limit,
    GError     **error
){
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), NULL);

    iface = LC_DATABASE_GET_IFACE(self);
    g_return_val_if_fail(iface->query_inbox_items != NULL, NULL);

    return iface->query_inbox_items(self, state, kind, session_key,
                                    since, limit, error);
}

LcDbInboxItem *
lc_database_get_inbox_item(LcDatabase *self, gint64 id, GError **error)
{
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), NULL);

    iface = LC_DATABASE_GET_IFACE(self);
    g_return_val_if_fail(iface->get_inbox_item != NULL, NULL);

    return iface->get_inbox_item(self, id, error);
}

gboolean
lc_database_update_inbox_item(
    LcDatabase  *self,
    gint64       id,
    const gchar *state,
    const gchar *answer,
    gint64       answered_at,
    GError     **error
){
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), FALSE);

    iface = LC_DATABASE_GET_IFACE(self);
    g_return_val_if_fail(iface->update_inbox_item != NULL, FALSE);

    return iface->update_inbox_item(self, id, state, answer,
                                    answered_at, error);
}

LcDbInboxItem *
lc_db_inbox_item_new(
    gint64       id,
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
    const gchar *answer
){
    LcDbInboxItem *row;

    row = g_slice_new0(LcDbInboxItem);
    row->id          = id;
    row->created_at  = created_at;
    row->updated_at  = updated_at;
    row->session_key = g_strdup(session_key);
    row->agent       = g_strdup(agent);
    row->kind        = g_strdup(kind);
    row->title       = g_strdup(title);
    row->body        = g_strdup(body);
    row->state       = g_strdup(state);
    row->priority    = g_strdup(priority);
    row->due_at      = due_at;
    row->links       = g_strdup(links);
    row->answered_at = answered_at;
    row->answer      = g_strdup(answer);

    return row;
}

void
lc_db_inbox_item_free(LcDbInboxItem *row)
{
    if (row == NULL)
        return;

    g_free(row->session_key);
    g_free(row->agent);
    g_free(row->kind);
    g_free(row->title);
    g_free(row->body);
    g_free(row->state);
    g_free(row->priority);
    g_free(row->links);
    g_free(row->answer);
    g_slice_free(LcDbInboxItem, row);
}

/* ---- Vocabularies ---- */

static const gchar * const inbox_kinds[] = {
    LC_INBOX_KIND_NOTE,
    LC_INBOX_KIND_ISSUE,
    LC_INBOX_KIND_QUESTION,
    LC_INBOX_KIND_ARTIFACT,
    LC_INBOX_KIND_DECISION_NEEDED,
    NULL
};

static const gchar * const inbox_states[] = {
    LC_INBOX_STATE_NEW,
    LC_INBOX_STATE_ACK,
    LC_INBOX_STATE_DONE,
    LC_INBOX_STATE_DISMISSED,
    NULL
};

static const gchar * const inbox_priorities[] = {
    LC_INBOX_PRIORITY_LOW,
    LC_INBOX_PRIORITY_NORMAL,
    LC_INBOX_PRIORITY_HIGH,
    LC_INBOX_PRIORITY_URGENT,
    NULL
};

static gboolean
vocab_contains(const gchar * const *vocab, const gchar *value)
{
    gsize i;

    if (value == NULL)
        return FALSE;

    for (i = 0; vocab[i] != NULL; i++)
        if (g_strcmp0(vocab[i], value) == 0)
            return TRUE;

    return FALSE;
}

gboolean
lc_inbox_kind_is_valid(const gchar *kind)
{
    return vocab_contains(inbox_kinds, kind);
}

gboolean
lc_inbox_state_is_valid(const gchar *state)
{
    return vocab_contains(inbox_states, state);
}

gboolean
lc_inbox_priority_is_valid(const gchar *priority)
{
    return vocab_contains(inbox_priorities, priority);
}

const gchar * const *
lc_inbox_kinds(gsize *out_n)
{
    if (out_n != NULL)
        *out_n = G_N_ELEMENTS(inbox_kinds) - 1;
    return inbox_kinds;
}

const gchar * const *
lc_inbox_states(gsize *out_n)
{
    if (out_n != NULL)
        *out_n = G_N_ELEMENTS(inbox_states) - 1;
    return inbox_states;
}

const gchar * const *
lc_inbox_priorities(gsize *out_n)
{
    if (out_n != NULL)
        *out_n = G_N_ELEMENTS(inbox_priorities) - 1;
    return inbox_priorities;
}

gboolean
lc_database_delete_inbox_item(LcDatabase *self, gint64 id, GError **error)
{
    LcDatabaseInterface *iface;

    g_return_val_if_fail(LC_IS_DATABASE(self), FALSE);

    iface = LC_DATABASE_GET_IFACE(self);
    g_return_val_if_fail(iface->delete_inbox_item != NULL, FALSE);

    return iface->delete_inbox_item(self, id, error);
}

/* Database result rows own their strings. Boxed copies must outlive the
 * query array independently; never share string storage with the source. */

G_DEFINE_BOXED_TYPE(LcDbSession, lc_db_session,
	lc_db_session_copy, lc_db_session_free)

LcDbSession *
lc_db_session_copy(const LcDbSession *row)
{
	LcDbSession *copy;

	g_return_val_if_fail(row != NULL, NULL);
	copy = g_new(LcDbSession, 1);
	*copy = *row;
	copy->session_key = g_strdup(row->session_key);
	copy->ai_session_id = g_strdup(row->ai_session_id);
	copy->sender = g_strdup(row->sender);
	copy->channel = g_strdup(row->channel);
	copy->room = g_strdup(row->room);
	copy->prompt_preview = g_strdup(row->prompt_preview);
	copy->ai_logins = g_strdup(row->ai_logins);
	return copy;
}

G_DEFINE_BOXED_TYPE(LcDbArchivedSession, lc_db_archived_session,
	lc_db_archived_session_copy, lc_db_archived_session_free)

LcDbArchivedSession *
lc_db_archived_session_copy(const LcDbArchivedSession *row)
{
	LcDbArchivedSession *copy;

	g_return_val_if_fail(row != NULL, NULL);
	copy = g_new(LcDbArchivedSession, 1);
	*copy = *row;
	copy->key = g_strdup(row->key);
	copy->ai_session_id = g_strdup(row->ai_session_id);
	copy->prompt_preview = g_strdup(row->prompt_preview);
	copy->ai_logins = g_strdup(row->ai_logins);
	return copy;
}

G_DEFINE_BOXED_TYPE(LcDbMessage, lc_db_message,
	lc_db_message_copy, lc_db_message_free)

LcDbMessage *
lc_db_message_copy(const LcDbMessage *row)
{
	LcDbMessage *copy;

	g_return_val_if_fail(row != NULL, NULL);
	copy = g_new(LcDbMessage, 1);
	*copy = *row;
	copy->id = g_strdup(row->id);
	copy->session_key = g_strdup(row->session_key);
	copy->ai_session_id = g_strdup(row->ai_session_id);
	copy->channel = g_strdup(row->channel);
	copy->room = g_strdup(row->room);
	copy->sender = g_strdup(row->sender);
	copy->body_preview = g_strdup(row->body_preview);
	copy->body = g_strdup(row->body);
	copy->message_id = g_strdup(row->message_id);
	copy->thread_id = g_strdup(row->thread_id);
	copy->task_id = g_strdup(row->task_id);
	copy->task_cgroup = g_strdup(row->task_cgroup);
	copy->session_dir = g_strdup(row->session_dir);
	return copy;
}

G_DEFINE_BOXED_TYPE(LcDbAuditEntry, lc_db_audit_entry,
	lc_db_audit_entry_copy, lc_db_audit_entry_free)

LcDbAuditEntry *
lc_db_audit_entry_copy(const LcDbAuditEntry *row)
{
	LcDbAuditEntry *copy;

	g_return_val_if_fail(row != NULL, NULL);
	copy = g_new(LcDbAuditEntry, 1);
	*copy = *row;
	copy->action = g_strdup(row->action);
	copy->channel = g_strdup(row->channel);
	copy->room = g_strdup(row->room);
	copy->sender = g_strdup(row->sender);
	copy->session_key = g_strdup(row->session_key);
	copy->detail = g_strdup(row->detail);
	return copy;
}

G_DEFINE_BOXED_TYPE(LcDbSkillRun, lc_db_skill_run,
	lc_db_skill_run_copy, lc_db_skill_run_free)

LcDbSkillRun *
lc_db_skill_run_copy(const LcDbSkillRun *row)
{
	LcDbSkillRun *copy;

	g_return_val_if_fail(row != NULL, NULL);
	copy = g_new(LcDbSkillRun, 1);
	*copy = *row;
	copy->skill_name = g_strdup(row->skill_name);
	copy->session_key = g_strdup(row->session_key);
	copy->channel = g_strdup(row->channel);
	copy->room = g_strdup(row->room);
	copy->sender = g_strdup(row->sender);
	copy->trigger_matched = g_strdup(row->trigger_matched);
	copy->outcome = g_strdup(row->outcome);
	copy->detail = g_strdup(row->detail);
	return copy;
}

G_DEFINE_BOXED_TYPE(LcDbTokenUsage, lc_db_token_usage,
	lc_db_token_usage_copy, lc_db_token_usage_free)

LcDbTokenUsage *
lc_db_token_usage_copy(const LcDbTokenUsage *row)
{
	LcDbTokenUsage *copy;

	g_return_val_if_fail(row != NULL, NULL);
	copy = g_new(LcDbTokenUsage, 1);
	*copy = *row;
	copy->session_key = g_strdup(row->session_key);
	copy->channel = g_strdup(row->channel);
	copy->room = g_strdup(row->room);
	copy->provider = g_strdup(row->provider);
	copy->model = g_strdup(row->model);
	copy->provider_session = g_strdup(row->provider_session);
	return copy;
}

G_DEFINE_BOXED_TYPE(LcDbInboxItem, lc_db_inbox_item,
	lc_db_inbox_item_copy, lc_db_inbox_item_free)

LcDbInboxItem *
lc_db_inbox_item_copy(const LcDbInboxItem *row)
{
	LcDbInboxItem *copy;

	g_return_val_if_fail(row != NULL, NULL);
	copy = g_new(LcDbInboxItem, 1);
	*copy = *row;
	copy->session_key = g_strdup(row->session_key);
	copy->agent = g_strdup(row->agent);
	copy->kind = g_strdup(row->kind);
	copy->title = g_strdup(row->title);
	copy->body = g_strdup(row->body);
	copy->state = g_strdup(row->state);
	copy->priority = g_strdup(row->priority);
	copy->links = g_strdup(row->links);
	copy->answer = g_strdup(row->answer);
	return copy;
}
