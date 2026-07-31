/*
 * lc-client.h - GObject client library for the LibreClaw REST API
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of liblc-client. It has minimal dependencies:
 * glib-2.0, gobject-2.0, gio-2.0, libsoup-3.0, json-glib-1.0.
 *
 * All complex responses return a JsonNode* (transfer full). The caller
 * must call json_node_unref() when done.
 *
 * Simple success/fail operations return gboolean.
 *
 * The metrics endpoint returns a gchar* (plain text). The caller must g_free().
 */

#ifndef LC_CLIENT_H
#define LC_CLIENT_H

#include <glib-object.h>
#include <gio/gio.h>
#include <json-glib/json-glib.h>

#include "lc-client-error.h"

G_BEGIN_DECLS

#define LC_TYPE_CLIENT (lc_client_get_type ())

G_DECLARE_FINAL_TYPE (LcClient, lc_client, LC, CLIENT, GObject)

/* ===================================================================== */
/* SSE event callback                                                     */
/* ===================================================================== */

/**
 * LcClientEventCallback:
 * @event_type: the SSE event type string (e.g. "message", "session")
 * @data: the raw JSON data string for the event
 * @user_data: user data passed to lc_client_stream_events()
 *
 * Called for each SSE event received from /api/v1/events.
 */
typedef void (*LcClientEventCallback) (const gchar *event_type,
                                       const gchar *data,
                                       gpointer     user_data);

/* ===================================================================== */
/* Constructor                                                            */
/* ===================================================================== */

LcClient *lc_client_new (const gchar *base_url,
                          const gchar *api_key);

/* ===================================================================== */
/* Sync methods — Unauthenticated                                         */
/* ===================================================================== */

JsonNode *lc_client_health    (LcClient *self, GError **error);
JsonNode *lc_client_ready     (LcClient *self, GError **error);

/* ===================================================================== */
/* Sync methods — Read scope                                              */
/* ===================================================================== */

JsonNode *lc_client_get_status      (LcClient    *self, GError **error);
JsonNode *lc_client_get_stats       (LcClient    *self, GError **error);
JsonNode *lc_client_list_channels   (LcClient    *self, GError **error);
JsonNode *lc_client_list_sessions   (LcClient    *self, GError **error);
JsonNode *lc_client_get_session     (LcClient    *self, const gchar *key,   GError **error);
JsonNode *lc_client_list_messages   (LcClient    *self, GError **error);
JsonNode *lc_client_list_cron_jobs  (LcClient    *self, GError **error);
JsonNode *lc_client_list_aliases    (LcClient    *self, GError **error);
JsonNode *lc_client_get_alias       (LcClient    *self, const gchar *name,  GError **error);

/* ===================================================================== */
/* Sync methods — Metrics scope                                           */
/* ===================================================================== */

gchar    *lc_client_get_metrics     (LcClient    *self, GError **error);

/* ===================================================================== */
/* Sync methods — Send scope                                              */
/* ===================================================================== */

gboolean  lc_client_send            (LcClient    *self,
                                     const gchar *alias,
                                     const gchar *channel,
                                     const gchar *room,
                                     const gchar *message,
                                     const gchar *send_at,
                                     GError     **error);

gboolean  lc_client_set_typing      (LcClient    *self,
                                     const gchar *alias,
                                     gboolean     typing,
                                     GError     **error);

/* ===================================================================== */
/* Sync methods — Broadcast scope                                         */
/* ===================================================================== */

JsonNode *lc_client_broadcast       (LcClient           *self,
                                     const gchar        *message,
                                     const gchar *const *aliases,
                                     GError            **error);

/* ===================================================================== */
/* Sync methods — Inject scope                                            */
/* ===================================================================== */

JsonNode *lc_client_inject          (LcClient    *self,
                                     const gchar *alias,
                                     const gchar *channel,
                                     const gchar *room,
                                     const gchar *message,
                                     const gchar *sender,
                                     const gchar *reply_alias,
                                     GError     **error);

/* ===================================================================== */
/* Sync methods — Aliases.manage scope                                    */
/* ===================================================================== */

gboolean  lc_client_create_alias    (LcClient    *self,
                                     const gchar *name,
                                     const gchar *channel,
                                     const gchar *room,
                                     GError     **error);

gboolean  lc_client_update_alias    (LcClient    *self,
                                     const gchar *name,
                                     const gchar *channel,
                                     const gchar *room,
                                     GError     **error);

gboolean  lc_client_delete_alias    (LcClient    *self,
                                     const gchar *name,
                                     GError     **error);

/* ===================================================================== */
/* Sync methods — Sessions.manage scope                                   */
/* ===================================================================== */

gboolean  lc_client_delete_session_history (LcClient    *self,
                                             const gchar *key,
                                             GError     **error);

/* ===================================================================== */
/* Sync methods — Cron.run scope                                          */
/* ===================================================================== */

gboolean  lc_client_run_cron_job    (LcClient    *self,
                                     const gchar *name,
                                     GError     **error);

/* ===================================================================== */
/* Sync methods — Subagent scopes (Since 0.24.0)                          */
/* ===================================================================== */

/* subagent.read */
JsonNode *lc_client_list_subagent_jobs (LcClient *self, GError **error);

/* subagent.read — includes the job's captured output */
JsonNode *lc_client_get_subagent_job   (LcClient    *self,
                                        const gchar *job_id,
                                        GError     **error);

/*
 * subagent.dispatch — runs @command via `bash -c` on the LibreClaw
 * host, unquoted.  Everything after @command is optional routing
 * metadata used to deliver the result back to a channel.
 */
JsonNode *lc_client_dispatch_subagent  (LcClient    *self,
                                        const gchar *command,
                                        const gchar *label,
                                        const gchar *channel,
                                        const gchar *room,
                                        const gchar *thread,
                                        const gchar *session_key,
                                        GError     **error);

/* subagent.dispatch */
JsonNode *lc_client_reap_subagent_jobs (LcClient *self, GError **error);

/* ===================================================================== */
/* Sync methods — Admin scope                                             */
/* ===================================================================== */

gboolean  lc_client_reload          (LcClient *self, GError **error);

/* ===================================================================== */
/* SSE — blocking stream (runs until cancelled or error)                  */
/* ===================================================================== */

gboolean  lc_client_stream_events   (LcClient              *self,
                                     GCancellable          *cancellable,
                                     LcClientEventCallback  callback,
                                     gpointer               user_data,
                                     GError               **error);

/* ===================================================================== */
/* Async methods — Unauthenticated                                        */
/* ===================================================================== */

void      lc_client_health_async    (LcClient            *self,
                                     GCancellable        *cancellable,
                                     GAsyncReadyCallback  callback,
                                     gpointer             user_data);
JsonNode *lc_client_health_finish   (LcClient            *self,
                                     GAsyncResult        *result,
                                     GError             **error);

void      lc_client_ready_async     (LcClient            *self,
                                     GCancellable        *cancellable,
                                     GAsyncReadyCallback  callback,
                                     gpointer             user_data);
JsonNode *lc_client_ready_finish    (LcClient            *self,
                                     GAsyncResult        *result,
                                     GError             **error);

/* ===================================================================== */
/* Async methods — Read scope                                             */
/* ===================================================================== */

void      lc_client_get_status_async      (LcClient            *self,
                                           GCancellable        *cancellable,
                                           GAsyncReadyCallback  callback,
                                           gpointer             user_data);
JsonNode *lc_client_get_status_finish     (LcClient            *self,
                                           GAsyncResult        *result,
                                           GError             **error);

void      lc_client_get_stats_async       (LcClient            *self,
                                           GCancellable        *cancellable,
                                           GAsyncReadyCallback  callback,
                                           gpointer             user_data);
JsonNode *lc_client_get_stats_finish      (LcClient            *self,
                                           GAsyncResult        *result,
                                           GError             **error);

void      lc_client_list_channels_async   (LcClient            *self,
                                           GCancellable        *cancellable,
                                           GAsyncReadyCallback  callback,
                                           gpointer             user_data);
JsonNode *lc_client_list_channels_finish  (LcClient            *self,
                                           GAsyncResult        *result,
                                           GError             **error);

void      lc_client_list_sessions_async   (LcClient            *self,
                                           GCancellable        *cancellable,
                                           GAsyncReadyCallback  callback,
                                           gpointer             user_data);
JsonNode *lc_client_list_sessions_finish  (LcClient            *self,
                                           GAsyncResult        *result,
                                           GError             **error);

void      lc_client_get_session_async     (LcClient            *self,
                                           const gchar         *key,
                                           GCancellable        *cancellable,
                                           GAsyncReadyCallback  callback,
                                           gpointer             user_data);
JsonNode *lc_client_get_session_finish    (LcClient            *self,
                                           GAsyncResult        *result,
                                           GError             **error);

void      lc_client_list_messages_async   (LcClient            *self,
                                           GCancellable        *cancellable,
                                           GAsyncReadyCallback  callback,
                                           gpointer             user_data);
JsonNode *lc_client_list_messages_finish  (LcClient            *self,
                                           GAsyncResult        *result,
                                           GError             **error);

void      lc_client_list_cron_jobs_async  (LcClient            *self,
                                           GCancellable        *cancellable,
                                           GAsyncReadyCallback  callback,
                                           gpointer             user_data);
JsonNode *lc_client_list_cron_jobs_finish (LcClient            *self,
                                           GAsyncResult        *result,
                                           GError             **error);

void      lc_client_list_aliases_async    (LcClient            *self,
                                           GCancellable        *cancellable,
                                           GAsyncReadyCallback  callback,
                                           gpointer             user_data);
JsonNode *lc_client_list_aliases_finish   (LcClient            *self,
                                           GAsyncResult        *result,
                                           GError             **error);

void      lc_client_get_alias_async       (LcClient            *self,
                                           const gchar         *name,
                                           GCancellable        *cancellable,
                                           GAsyncReadyCallback  callback,
                                           gpointer             user_data);
JsonNode *lc_client_get_alias_finish      (LcClient            *self,
                                           GAsyncResult        *result,
                                           GError             **error);

/* ===================================================================== */
/* Async methods — Metrics scope                                          */
/* ===================================================================== */

void      lc_client_get_metrics_async     (LcClient            *self,
                                           GCancellable        *cancellable,
                                           GAsyncReadyCallback  callback,
                                           gpointer             user_data);
gchar    *lc_client_get_metrics_finish    (LcClient            *self,
                                           GAsyncResult        *result,
                                           GError             **error);

/* ===================================================================== */
/* Async methods — Send scope                                             */
/* ===================================================================== */

void      lc_client_send_async            (LcClient            *self,
                                           const gchar         *alias,
                                           const gchar         *channel,
                                           const gchar         *room,
                                           const gchar         *message,
                                           const gchar         *send_at,
                                           GCancellable        *cancellable,
                                           GAsyncReadyCallback  callback,
                                           gpointer             user_data);
gboolean  lc_client_send_finish           (LcClient            *self,
                                           GAsyncResult        *result,
                                           GError             **error);

void      lc_client_set_typing_async      (LcClient            *self,
                                           const gchar         *alias,
                                           gboolean             typing,
                                           GCancellable        *cancellable,
                                           GAsyncReadyCallback  callback,
                                           gpointer             user_data);
gboolean  lc_client_set_typing_finish     (LcClient            *self,
                                           GAsyncResult        *result,
                                           GError             **error);

/* ===================================================================== */
/* Async methods — Broadcast scope                                        */
/* ===================================================================== */

void      lc_client_broadcast_async       (LcClient            *self,
                                           const gchar         *message,
                                           const gchar *const  *aliases,
                                           GCancellable        *cancellable,
                                           GAsyncReadyCallback  callback,
                                           gpointer             user_data);
JsonNode *lc_client_broadcast_finish      (LcClient            *self,
                                           GAsyncResult        *result,
                                           GError             **error);

/* ===================================================================== */
/* Async methods — Inject scope                                           */
/* ===================================================================== */

void      lc_client_inject_async          (LcClient            *self,
                                           const gchar         *alias,
                                           const gchar         *channel,
                                           const gchar         *room,
                                           const gchar         *message,
                                           const gchar         *sender,
                                           const gchar         *reply_alias,
                                           GCancellable        *cancellable,
                                           GAsyncReadyCallback  callback,
                                           gpointer             user_data);
JsonNode *lc_client_inject_finish         (LcClient            *self,
                                           GAsyncResult        *result,
                                           GError             **error);

/* ===================================================================== */
/* Async methods — Aliases.manage scope                                   */
/* ===================================================================== */

void      lc_client_create_alias_async    (LcClient            *self,
                                           const gchar         *name,
                                           const gchar         *channel,
                                           const gchar         *room,
                                           GCancellable        *cancellable,
                                           GAsyncReadyCallback  callback,
                                           gpointer             user_data);
gboolean  lc_client_create_alias_finish   (LcClient            *self,
                                           GAsyncResult        *result,
                                           GError             **error);

void      lc_client_update_alias_async    (LcClient            *self,
                                           const gchar         *name,
                                           const gchar         *channel,
                                           const gchar         *room,
                                           GCancellable        *cancellable,
                                           GAsyncReadyCallback  callback,
                                           gpointer             user_data);
gboolean  lc_client_update_alias_finish   (LcClient            *self,
                                           GAsyncResult        *result,
                                           GError             **error);

void      lc_client_delete_alias_async    (LcClient            *self,
                                           const gchar         *name,
                                           GCancellable        *cancellable,
                                           GAsyncReadyCallback  callback,
                                           gpointer             user_data);
gboolean  lc_client_delete_alias_finish   (LcClient            *self,
                                           GAsyncResult        *result,
                                           GError             **error);

/* ===================================================================== */
/* Async methods — Sessions.manage scope                                  */
/* ===================================================================== */

void      lc_client_delete_session_history_async  (LcClient            *self,
                                                   const gchar         *key,
                                                   GCancellable        *cancellable,
                                                   GAsyncReadyCallback  callback,
                                                   gpointer             user_data);
gboolean  lc_client_delete_session_history_finish (LcClient            *self,
                                                   GAsyncResult        *result,
                                                   GError             **error);

/* ===================================================================== */
/* Async methods — Cron.run scope                                         */
/* ===================================================================== */

void      lc_client_run_cron_job_async    (LcClient            *self,
                                           const gchar         *name,
                                           GCancellable        *cancellable,
                                           GAsyncReadyCallback  callback,
                                           gpointer             user_data);
gboolean  lc_client_run_cron_job_finish   (LcClient            *self,
                                           GAsyncResult        *result,
                                           GError             **error);

/* ===================================================================== */
/* Async methods — Admin scope                                            */
/* ===================================================================== */

void      lc_client_reload_async          (LcClient            *self,
                                           GCancellable        *cancellable,
                                           GAsyncReadyCallback  callback,
                                           gpointer             user_data);
gboolean  lc_client_reload_finish         (LcClient            *self,
                                           GAsyncResult        *result,
                                           GError             **error);

G_END_DECLS

#endif /* LC_CLIENT_H */
