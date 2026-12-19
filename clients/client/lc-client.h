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
/* Sync methods — Costs / Skills / Bridge (Since 0.25.0)                  */
/* ===================================================================== */

/*
 * costs — aggregated token spend.
 * @group_by: "model" | "provider" | "room" | "day", or %NULL for the
 *   server default ("model").
 * @since: Unix seconds; 0 for all time.
 */
JsonNode *lc_client_get_costs        (LcClient    *self,
                                      const gchar *group_by,
                                      gint64       since,
                                      GError     **error);

/* read — loaded skills with triggers, payload kind and run counts */
JsonNode *lc_client_list_skills      (LcClient *self, GError **error);

/* read — recent activations of one skill, newest first */
JsonNode *lc_client_get_skill_runs   (LcClient    *self,
                                      const gchar *skill_name,
                                      GError     **error);

/* bridge.read — tools exposed by every connected bridge */
JsonNode *lc_client_list_bridge_tools (LcClient *self, GError **error);

/*
 * bridge.invoke — call a bridge tool.
 * @name is the qualified "&lt;bridge&gt;__&lt;endpoint&gt;__&lt;tool&gt;" form returned
 * by lc_client_list_bridge_tools().
 */
JsonNode *lc_client_call_bridge_tool (LcClient    *self,
                                      const gchar *name,
                                      JsonNode    *arguments,
                                      GError     **error);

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
/* Async methods — rooms.create scope (Since 0.43.0, VENTURE #478)        */
/* ===================================================================== */

/**
 * lc_client_create_room_async:
 * @self: an #LcClient
 * @request: (transfer none): the body of `POST /api/v1/rooms`
 *   (`invitees`, and optionally `channel`, `name`, `topic`, `encrypted`,
 *   `is_direct`, `parent_space`); sent as it stands, the daemon checks it
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * Creates a Matrix room or direct chat.  The request and its answer
 * are read without blocking: no part of it waits on the caller's main
 * loop.  Needs the `rooms.create` scope.
 */
void      lc_client_create_room_async     (LcClient            *self,
                                           JsonObject          *request,
                                           GCancellable        *cancellable,
                                           GAsyncReadyCallback  callback,
                                           gpointer             user_data);

/**
 * lc_client_create_room_finish:
 * @self: an #LcClient
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the answer (`room_id`,
 *   `session_keys`, `warnings`, ...), or %NULL with @error set
 */
JsonNode *lc_client_create_room_finish    (LcClient            *self,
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

/* ------------------------------------------------------------------ */
/* whoami / audit / skills.run / inbox (Since 0.25.0)                   */
/* ------------------------------------------------------------------ */

/**
 * lc_client_whoami:
 * @self: an #LcClient
 * @error: (nullable): return location for a #GError
 *
 * Reports what the configured key is: its name, scopes, a per-scope
 * `can` map, and any session binding.  Needs no scope of its own.
 *
 * Returns: (transfer full) (nullable): the JSON response
 *
 * Since: 0.25.0
 */
JsonNode *
lc_client_whoami (LcClient *self, GError **error);

/**
 * lc_client_query_audit:
 * @self: an #LcClient
 * @action: (nullable): filter by action
 * @channel: (nullable): filter by channel
 * @sender: (nullable): filter by sender
 * @since: unix seconds lower bound, or 0
 * @limit: maximum rows, or 0 for the server default
 * @error: (nullable): return location for a #GError
 *
 * Returns: (transfer full) (nullable): a JSON array of audit entries
 *
 * Since: 0.25.0
 */
JsonNode *
lc_client_query_audit (LcClient    *self,
                        const gchar *action,
                        const gchar *channel,
                        const gchar *sender,
                        gint64       since,
                        gint         limit,
                        GError     **error);

/**
 * lc_client_run_skill:
 * @self: an #LcClient
 * @name: the skill name
 * @channel: (nullable): routing channel for a shell skill's result
 * @room: (nullable): routing room for a shell skill's result
 * @error: (nullable): return location for a #GError
 *
 * Runs a skill.  A shell-payload skill is dispatched as a subagent job
 * and the response carries its `job_id`; an AI-prompt skill resolves to
 * its `prompt` for the caller to run.  Requires the `skills.run` scope.
 *
 * Returns: (transfer full) (nullable): the JSON response
 *
 * Since: 0.25.0
 */
JsonNode *
lc_client_run_skill (LcClient    *self,
                      const gchar *name,
                      const gchar *channel,
                      const gchar *room,
                      GError     **error);

/**
 * lc_client_list_inbox:
 * @self: an #LcClient
 * @state: (nullable): filter by state
 * @kind: (nullable): filter by kind
 * @session_key: (nullable): filter to one session
 * @since: unix seconds lower bound, or 0
 * @limit: maximum rows, or 0 for the server default
 * @error: (nullable): return location for a #GError
 *
 * Returns: (transfer full) (nullable): a JSON array of inbox items
 *
 * Since: 0.25.0
 */
JsonNode *
lc_client_list_inbox (LcClient    *self,
                       const gchar *state,
                       const gchar *kind,
                       const gchar *session_key,
                       gint64       since,
                       gint         limit,
                       GError     **error);

/**
 * lc_client_get_inbox_item:
 * @self: an #LcClient
 * @id: the item id
 * @error: (nullable): return location for a #GError
 *
 * Returns: (transfer full) (nullable): the item as JSON
 *
 * Since: 0.25.0
 */
JsonNode *
lc_client_get_inbox_item (LcClient *self, gint64 id, GError **error);

/**
 * lc_client_create_inbox_item:
 * @self: an #LcClient
 * @kind: (nullable): one of note, issue, question, artifact,
 *   decision-needed; defaults to note
 * @title: one-line summary; required
 * @body_text: (nullable): the detail
 * @priority: (nullable): low, normal, high or urgent; defaults to normal
 * @due_at: unix seconds, or 0 for none
 * @links: (nullable): related references
 * @error: (nullable): return location for a #GError
 *
 * Returns: (transfer full) (nullable): JSON carrying the new item's `id`
 *
 * Since: 0.25.0
 */
JsonNode *
lc_client_create_inbox_item (LcClient    *self,
                              const gchar *kind,
                              const gchar *title,
                              const gchar *body_text,
                              const gchar *priority,
                              gint64       due_at,
                              const gchar *links,
                              GError     **error);

/**
 * lc_client_update_inbox_item:
 * @self: an #LcClient
 * @id: the item id
 * @state: (nullable): new state, or %NULL to leave unchanged
 * @answer: (nullable): answer text, or %NULL to leave unchanged
 * @error: (nullable): return location for a #GError
 *
 * At least one of @state or @answer must be given.
 *
 * Returns: %TRUE on success
 *
 * Since: 0.25.0
 */
gboolean
lc_client_update_inbox_item (LcClient    *self,
                              gint64       id,
                              const gchar *state,
                              const gchar *answer,
                              GError     **error);

/* ------------------------------------------------------------------ */
/* Subagent: async variants (Since 0.25.0)                             */
/* ------------------------------------------------------------------ */

void      lc_client_list_subagent_jobs_async  (LcClient            *self,
                                               GCancellable        *cancellable,
                                               GAsyncReadyCallback  callback,
                                               gpointer             user_data);
JsonNode *lc_client_list_subagent_jobs_finish (LcClient     *self,
                                               GAsyncResult *result,
                                               GError      **error);

void      lc_client_get_subagent_job_async    (LcClient            *self,
                                               const gchar         *job_id,
                                               GCancellable        *cancellable,
                                               GAsyncReadyCallback  callback,
                                               gpointer             user_data);
JsonNode *lc_client_get_subagent_job_finish   (LcClient     *self,
                                               GAsyncResult *result,
                                               GError      **error);

/* See the sync variant: @command runs via `bash -c`, unquoted. */
void      lc_client_dispatch_subagent_async   (LcClient            *self,
                                               const gchar         *command,
                                               const gchar         *label,
                                               const gchar         *channel,
                                               const gchar         *room,
                                               const gchar         *thread,
                                               const gchar         *session_key,
                                               GCancellable        *cancellable,
                                               GAsyncReadyCallback  callback,
                                               gpointer             user_data);
JsonNode *lc_client_dispatch_subagent_finish  (LcClient     *self,
                                               GAsyncResult *result,
                                               GError      **error);

void      lc_client_reap_subagent_jobs_async  (LcClient            *self,
                                               GCancellable        *cancellable,
                                               GAsyncReadyCallback  callback,
                                               gpointer             user_data);
JsonNode *lc_client_reap_subagent_jobs_finish (LcClient     *self,
                                               GAsyncResult *result,
                                               GError      **error);

/**
 * lc_client_dispatch_subagent_prompt:
 * @self: an #LcClient
 * @prompt: the prompt to run as a background agent
 * @model: (nullable): model alias or identifier
 * @label: (nullable): short description recorded on the job
 * @channel: (nullable): channel to route the result back to
 * @room: (nullable): room to route the result back to
 * @thread: (nullable): thread to route the result back to
 * @session_key: (nullable): requesting session
 * @ephemeral: %TRUE to run in a throwaway temp dir with no workspace
 *   bootstrap, %FALSE to run in `agent.workspace` like a normal agent
 * @error: (nullable): return location for a #GError
 *
 * Runs @prompt as a detached agent job. The prompt is shell-quoted
 * server-side, so text containing quotes, backticks or `$(...)` is text.
 *
 * Requires `subagent.dispatch` -- the same scope as a shell dispatch,
 * because a spawned agent has tool access.
 *
 * Returns: (transfer full) (nullable): JSON carrying the new `job_id`
 *
 * Since: 0.25.2
 */
JsonNode *
lc_client_dispatch_subagent_prompt (LcClient    *self,
                                     const gchar *prompt,
                                     const gchar *model,
                                     const gchar *label,
                                     const gchar *channel,
                                     const gchar *room,
                                     const gchar *thread,
                                     const gchar *session_key,
                                     gboolean     ephemeral,
                                     GError     **error);

G_END_DECLS

#endif /* LC_CLIENT_H */
