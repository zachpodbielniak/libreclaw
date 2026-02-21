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
 *
 * The virtual table for the #LcDatabase interface.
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

    /*< private >*/
    gpointer _reserved[8];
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
GPtrArray * lc_database_load_sessions   (LcDatabase *self, GError **error);
gboolean    lc_database_remove_session  (LcDatabase *self, const gchar *key,
                                         GError **error);

/* archived sessions */
gboolean    lc_database_save_archived_session   (LcDatabase  *self,
                                                 const gchar *key,
                                                 const gchar *ai_session_id,
                                                 const gchar *prompt_preview,
                                                 gint64       created_at,
                                                 gint64       closed_at,
                                                 GError     **error);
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
GPtrArray * lc_database_load_messages   (LcDatabase *self, GError **error);
gboolean    lc_database_remove_message  (LcDatabase *self, const gchar *id,
                                         GError **error);
guint       lc_database_load_next_seq   (LcDatabase *self);
gboolean    lc_database_save_next_seq   (LcDatabase *self, guint seq,
                                         GError **error);

/* audit */
gboolean    lc_database_add_audit_entry (LcDatabase  *self,
                                         const gchar *action,
                                         const gchar *channel,
                                         const gchar *room,
                                         const gchar *sender,
                                         const gchar *session_key,
                                         const gchar *detail,
                                         GError     **error);
GPtrArray * lc_database_query_audit     (LcDatabase  *self,
                                         const gchar *action,
                                         const gchar *channel,
                                         const gchar *sender,
                                         gint64       since,
                                         gint         limit,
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
} LcDbSession;

LcDbSession * lc_db_session_new  (const gchar *session_key,
                                  const gchar *ai_session_id,
                                  const gchar *sender,
                                  const gchar *channel,
                                  const gchar *room,
                                  const gchar *prompt_preview,
                                  gint64       created_at);
void          lc_db_session_free (LcDbSession *row);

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
} LcDbArchivedSession;

LcDbArchivedSession * lc_db_archived_session_new  (const gchar *key,
                                                   const gchar *ai_session_id,
                                                   const gchar *prompt_preview,
                                                   gint64       created_at,
                                                   gint64       closed_at);
void                  lc_db_archived_session_free  (LcDbArchivedSession *row);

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

G_END_DECLS
