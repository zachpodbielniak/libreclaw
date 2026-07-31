/*
 * lc-database.c - Abstract database interface
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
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
    row->ai_session_id  = g_strdup(ai_session_id);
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
    row->ai_session_id  = g_strdup(ai_session_id);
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
    row->ai_session_id  = g_strdup(ai_session_id);
    row->channel        = g_strdup(channel);
    row->room           = g_strdup(room);
    row->sender         = g_strdup(sender);
    row->body_preview   = g_strdup(body_preview);
    row->received_at    = received_at;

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
    g_slice_free(LcDbTokenUsage, row);
}
