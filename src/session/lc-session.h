/*
 * lc-session.h - AI conversation session backed by AiClaudeCodeClient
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
#include <gio/gio.h>

G_BEGIN_DECLS

#define LC_TYPE_SESSION (lc_session_get_type())
G_DECLARE_FINAL_TYPE(LcSession, lc_session, LC, SESSION, GObject)

/**
 * lc_session_new:
 * @session_key: the unique key identifying this session
 * @model: the AI model identifier to use (e.g. "claude-opus-4-6")
 * @system_prompt: the system prompt to prime the AI session with
 * @workspace: the filesystem path to use as the working directory
 *
 * Creates a new #LcSession that wraps an AiClaudeCodeClient instance.
 * The session manages conversation state and delegates message
 * processing to the underlying AI client.
 *
 * Returns: (transfer full): a new #LcSession
 */
LcSession *
lc_session_new(
    const gchar *session_key,
    const gchar *model,
    const gchar *system_prompt,
    const gchar *workspace
);

/**
 * lc_session_process_message_async:
 * @self: an #LcSession
 * @msg: the inbound message to process
 * @cancellable: (nullable): a #GCancellable, or %NULL
 * @cb: (scope async): the callback to invoke when processing completes
 * @data: (closure): user data for @cb
 *
 * Asynchronously processes an inbound message through the AI backend.
 * The session transitions to %LC_SESSION_STATE_PROCESSING while the
 * request is in flight. Retrieve the result with
 * lc_session_process_message_finish().
 */
void
lc_session_process_message_async(
    LcSession          *self,
    LcInboundMessage   *msg,
    GCancellable       *cancellable,
    GAsyncReadyCallback cb,
    gpointer            data
);

/**
 * lc_session_process_message_finish:
 * @self: an #LcSession
 * @result: the #GAsyncResult from the callback
 * @error: (nullable): return location for a #GError, or %NULL
 *
 * Completes an asynchronous message processing operation started
 * with lc_session_process_message_async().
 *
 * Returns: (transfer full) (nullable): the outbound response message,
 *   or %NULL on error
 */
LcOutboundMessage *
lc_session_process_message_finish(
    LcSession    *self,
    GAsyncResult *result,
    GError      **error
);

/**
 * lc_session_get_session_key:
 * @self: an #LcSession
 *
 * Retrieves the unique session key string that identifies this session.
 *
 * Returns: (transfer none): the session key
 */
const gchar * lc_session_get_session_key(LcSession *self);

/**
 * lc_session_get_state:
 * @self: an #LcSession
 *
 * Retrieves the current processing state of the session.
 *
 * Returns: the current #LcSessionState
 */
LcSessionState lc_session_get_state(LcSession *self);

/**
 * lc_session_get_last_activity:
 * @self: an #LcSession
 *
 * Retrieves the unix timestamp (seconds since epoch) of the last
 * message processed by this session.
 *
 * Returns: the last activity timestamp
 */
gint64        lc_session_get_last_activity(LcSession *self);

/**
 * lc_session_is_expired:
 * @self: an #LcSession
 * @timeout_minutes: the inactivity timeout in minutes
 *
 * Checks whether the session has been idle longer than the specified
 * timeout. An expired session should be reaped by the session manager.
 *
 * Returns: %TRUE if the session is expired
 */
gboolean      lc_session_is_expired(LcSession *self,
                                    gint       timeout_minutes);

/**
 * lc_session_get_queue_length:
 * @self: an #LcSession
 *
 * Returns the number of messages waiting in the session's queue.
 * Does not include the message currently being processed.
 *
 * Returns: the queue length
 */
guint         lc_session_get_queue_length(LcSession *self);

/**
 * lc_session_get_ai_session_id:
 * @self: an #LcSession
 *
 * Returns the underlying AI provider's session identifier (e.g.
 * the Claude Code --resume UUID). This is set automatically after
 * the first successful AI call and can be used for persistence.
 *
 * Returns: (transfer none) (nullable): the AI session UUID, or %NULL
 */
const gchar * lc_session_get_ai_session_id(LcSession *self);

/**
 * lc_session_set_ai_session_id:
 * @self: an #LcSession
 * @session_id: the AI provider session identifier to restore
 *
 * Sets the underlying AI provider's session identifier, allowing
 * a previously persisted session to be resumed on restart.
 */
void          lc_session_set_ai_session_id(LcSession   *self,
                                           const gchar *session_id);

/**
 * lc_session_set_hooks:
 * @self: an #LcSession
 * @hooks: (nullable): an #LcHooks containing per-hook-point commands,
 *   or %NULL to clear all hooks
 *
 * Sets the lifecycle hooks for this session. The hooks object is
 * deep-copied. session_start, pre_prompt, and post_prompt hooks
 * are executed during message processing.
 */
void          lc_session_set_hooks(LcSession     *self,
                                   const LcHooks *hooks);

G_END_DECLS
