/*
 * lc-session.h - AI conversation session backed by AiCliClient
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
 * @cb: (scope async) (closure data): the callback to invoke when processing completes
 * @data: user data for @cb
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
 * lc_session_set_last_activity:
 * @self: an #LcSession
 * @last_activity: unix time, in seconds, of the last activity
 *
 * Sets the inactivity clock. The session manager restores a saved
 * clock through this. The reaper reads it back with
 * lc_session_get_last_activity().
 *
 * Since: 0.30.14
 */
void          lc_session_set_last_activity(LcSession *self,
                                           gint64     last_activity);

/**
 * lc_session_is_expired:
 * @self: an #LcSession
 * @timeout_minutes: the inactivity timeout in minutes, or -1 for never
 *
 * Checks whether the session has been idle longer than the specified
 * timeout. An expired session should be reaped by the session manager.
 * A session processing a turn is never idle and cannot expire.
 * If @timeout_minutes is -1, the session never expires.
 *
 * Returns: %TRUE if the session is expired
 */
gboolean      lc_session_is_expired(LcSession *self,
                                    gint       timeout_minutes);

/**
 * lc_session_is_busy:
 * @self: an #LcSession
 *
 * Whether the session has a turn running or messages queued for one.
 * A busy session is never evicted to make room for another (see
 * lc_session_manager_get_or_create()).
 *
 * Returns: %TRUE if a turn is running or queued
 *
 * Since: 0.30.13
 */
gboolean      lc_session_is_busy(LcSession *self);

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
 * lc_session_get_persistent_session_id:
 * @self: an #LcSession
 *
 * The session id worth saving: the agent's own backend's conversation.
 * The same as lc_session_get_ai_session_id() unless the session is on a
 * failover fallback, in which case it is the id the primary's login
 * parked when the session moved -- restored after a restart, the
 * session comes back on the primary, and handing it the fallback's id
 * would resume nothing.
 *
 * Returns: (transfer none) (nullable): the session id, or %NULL
 *
 * Since: 0.29.0
 */
const gchar * lc_session_get_persistent_session_id(LcSession *self);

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
 * lc_session_get_ai_client:
 * @self: an #LcSession
 *
 * Returns the underlying AI client object.  Primarily used so the
 * application can poke provider-specific properties (e.g. the tmux
 * client's debug-preserve-tmux flag) after a swap.
 *
 * Returns: (transfer none) (nullable): the #AiCliClient, or %NULL
 */
AiCliClient * lc_session_get_ai_client(LcSession *self);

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

/**
 * lc_session_get_model:
 * @self: an #LcSession
 *
 * Returns the primary AI model identifier for this session.
 *
 * Returns: (transfer none): the model identifier
 */
const gchar * lc_session_get_model(LcSession *self);

/**
 * lc_session_set_model:
 * @self: an #LcSession
 * @model: the new AI model identifier
 *
 * Changes the primary model for this session. Updates both the
 * internal model string and the underlying AI client. If a model
 * fallback chain is set, the first entry is also updated.
 */
void          lc_session_set_model(LcSession   *self,
                                   const gchar *model);

/**
 * lc_session_get_effort_level:
 * @self: an #LcSession
 *
 * Returns the current reasoning effort level.
 *
 * Returns: (transfer none) (nullable): the effort level string
 */
const gchar * lc_session_get_effort_level(LcSession *self);

/**
 * lc_session_set_effort_level:
 * @self: an #LcSession
 * @effort_level: (nullable): effort level (low/medium/high/max),
 *   or %NULL to use the provider default
 *
 * Sets the reasoning effort level. Updates the underlying AI client.
 */
void          lc_session_set_effort_level(LcSession   *self,
                                          const gchar *effort_level);

/**
 * lc_session_set_model_chain:
 * @self: an #LcSession
 * @models: (nullable): a %NULL-terminated array of model identifiers,
 *   or %NULL to use the single model set at construction
 *
 * Sets the fallback model chain for this session. When the primary
 * model fails with a retryable error (rate limit, server error,
 * timeout, etc.), subsequent models in the chain are tried in order.
 * The array is deep-copied.
 */
void lc_session_set_model_chain(LcSession   *self,
                                const GStrv  models);

/**
 * lc_session_set_failover:
 * @self: an #LcSession
 * @failover: (nullable): the app's failover list, or %NULL for none
 *
 * Hands the session the ordered list of backends it continues on when
 * its own refuses a turn on a usage limit, a rate limit, a sign-out or
 * an outage (see #LcFailover).  The session routes each turn as it is
 * taken off the queue, and puts a refused message back on the queue for
 * the next backend rather than reporting the refusal.
 *
 * Different from the model chain: that retries other *models* of the
 * same backend on transient errors, inside one turn; this moves the
 * conversation to another *backend* -- possibly another CLI, whose
 * session does not carry the conversation -- for as long as the limit
 * holds.
 *
 * Replacing the list, or taking it away, puts a session that was on a
 * fallback back on the primary (Since 0.47.0): the new list's first
 * entry, or the old one's when there is no new list.
 *
 * Since: 0.29.0
 */
void lc_session_set_failover(LcSession  *self,
                             LcFailover *failover);

/**
 * lc_session_get_failover:
 * @self: an #LcSession
 *
 * Returns: (transfer none) (nullable): the failover list
 *
 * Since: 0.29.0
 */
LcFailover *lc_session_get_failover(LcSession *self);

/**
 * lc_session_get_failover_index:
 * @self: an #LcSession
 *
 * Which entry of the failover list the session's last (or running) turn
 * was routed to: 0 for the primary, 1.. for a fallback, -1 when the list
 * did not route it (no list, or the session is on another provider by a
 * per-room override).
 *
 * Returns: the entry index, or -1
 *
 * Since: 0.29.0
 */
gint lc_session_get_failover_index(LcSession *self);

/**
 * lc_session_swap_cli_client:
 * @self: an #LcSession
 * @model: the model identifier to use
 * @cli_type: (nullable): one of "claude-code", "claude-tmux",
 *   "opencode", or "grok-build".  %NULL or any unknown value defaults
 *   to "claude-code".
 *
 * Replaces the session's CLI client with a new instance of the
 * specified type. Used when switching between provider types
 * (e.g. via !swap_model) or per-room config overrides.
 *
 * "claude-tmux" drives the claude CLI in interactive TUI mode via
 * an ephemeral tmux session.  Functionally equivalent to
 * "claude-code" for the response shape, but billed against normal
 * subscription usage rather than the Agent SDK credit pool (relevant
 * from 2026-06-15 when the Agent SDK billing change takes effect).
 */
void lc_session_swap_cli_client(LcSession   *self,
                                const gchar *model,
                                const gchar *cli_type);

/* ---- Conversation metadata ---- */

/**
 * lc_session_get_sender:
 * @self: an #LcSession
 *
 * Returns the user ID of whoever initiated this conversation.
 *
 * Returns: (transfer none) (nullable): the sender ID
 */
const gchar * lc_session_get_sender(LcSession *self);

/**
 * lc_session_set_sender:
 * @self: an #LcSession
 * @sender: the sender user ID
 */
void          lc_session_set_sender(LcSession   *self,
                                    const gchar *sender);

/**
 * lc_session_get_channel:
 * @self: an #LcSession
 *
 * Returns the channel name this conversation originated from.
 *
 * Returns: (transfer none) (nullable): the channel name
 */
const gchar * lc_session_get_channel(LcSession *self);

/**
 * lc_session_set_channel:
 * @self: an #LcSession
 * @channel: the channel name
 */
void          lc_session_set_channel(LcSession   *self,
                                     const gchar *channel);

/**
 * lc_session_get_room:
 * @self: an #LcSession
 *
 * Returns the room ID this conversation originated from.
 *
 * Returns: (transfer none) (nullable): the room ID
 */
const gchar * lc_session_get_room(LcSession *self);

/**
 * lc_session_set_room:
 * @self: an #LcSession
 * @room: the room ID
 */
void          lc_session_set_room(LcSession   *self,
                                  const gchar *room);

/**
 * lc_session_get_prompt_preview:
 * @self: an #LcSession
 *
 * Returns a short preview of the initial prompt that started this
 * conversation (first ~50 characters).
 *
 * Returns: (transfer none) (nullable): the prompt preview
 */
const gchar * lc_session_get_prompt_preview(LcSession *self);

/**
 * lc_session_set_prompt_preview:
 * @self: an #LcSession
 * @preview: the prompt preview text
 */
void          lc_session_set_prompt_preview(LcSession   *self,
                                            const gchar *preview);

/**
 * lc_session_get_created_at:
 * @self: an #LcSession
 *
 * Returns the unix timestamp when this session was created.
 *
 * Returns: the creation timestamp
 */
gint64        lc_session_get_created_at(LcSession *self);

/**
 * lc_session_set_created_at:
 * @self: an #LcSession
 * @created_at: the unix timestamp
 */
void          lc_session_set_created_at(LcSession *self,
                                        gint64     created_at);

/* ---- Backpressure ---- */

/**
 * lc_session_set_max_queue_depth:
 * @self: an #LcSession
 * @max_depth: maximum queue depth (0 = unlimited)
 * @overflow: behavior when queue is full
 *
 * Configures session backpressure. When the queue reaches @max_depth,
 * new messages are handled according to @overflow.
 */
void lc_session_set_max_queue_depth(LcSession               *self,
                                    guint                     max_depth,
                                    LcQueueOverflowBehavior   overflow);

/**
 * lc_session_get_max_queue_depth:
 * @self: an #LcSession
 *
 * Returns: the configured maximum queue depth (0 = unlimited)
 */
guint lc_session_get_max_queue_depth(LcSession *self);

/* ---- Per-turn prompt suffix ---- */

/**
 * lc_session_set_prompt_suffix:
 * @self: an #LcSession
 * @suffix: (nullable): text appended to every turn, or %NULL to clear
 *
 * Sets text appended to the body of *every* turn this session runs,
 * after the sender header and any pre_prompt hook output.
 *
 * For rules that must hold on turn 200 as much as turn 1 and cannot be
 * left to the system prompt -- a resumed CLI session never re-receives
 * that, and a long conversation drifts away from anything said only
 * once at the start.
 *
 * It is applied inside the session because that is the single point
 * every turn passes through.  Applying it at the caller reaches only
 * inbound channel messages; cron jobs, webhook prompts, session resumes
 * and AI commands build their own message and go straight to
 * lc_session_process_message_async().
 *
 * Since: 0.25.10
 */
void
lc_session_set_prompt_suffix(LcSession   *self,
                             const gchar *suffix);

/**
 * lc_session_get_prompt_suffix:
 * @self: an #LcSession
 *
 * Returns: (transfer none) (nullable): the per-turn suffix, or %NULL
 *
 * Since: 0.25.10
 */
const gchar *
lc_session_get_prompt_suffix(LcSession *self);

/* ---- Turn watchdog ---- */

/**
 * lc_session_set_watchdog_timeout:
 * @self: an #LcSession
 * @timeout_seconds: watchdog budget in seconds (0 disables)
 *
 * Configures the turn watchdog.  If an in-flight AI turn has not
 * completed after @timeout_seconds, its #GCancellable is cancelled so
 * the worker unwinds through the normal error path, `processing`
 * clears, and the queued backlog drains — instead of the session
 * freezing forever behind a wedged turn.  Must comfortably exceed
 * the longest legitimate turn (the claude-tmux inactivity budget is
 * 10 minutes by default). Disabled by default so long-running turns
 * can complete; set a positive budget to opt in.
 *
 * Since: 0.23.3
 */
void lc_session_set_watchdog_timeout(LcSession *self,
                                     guint      timeout_seconds);

/**
 * lc_session_get_watchdog_timeout:
 * @self: an #LcSession
 *
 * Returns: the watchdog budget in seconds (0 = disabled)
 *
 * Since: 0.23.3
 */
guint lc_session_get_watchdog_timeout(LcSession *self);

/* ---- Smart routing ---- */

/**
 * lc_session_set_routing:
 * @self: an #LcSession
 * @routing_config: (nullable): the routing configuration
 * @profile: the active routing profile for this session
 *
 * Configures smart routing for this session.  When set, the session
 * will score each inbound prompt and potentially swap the underlying
 * provider before the AI call.
 */
void lc_session_set_routing(LcSession             *self,
                            const LcRoutingConfig *routing_config,
                            LcRoutingProfile       profile);

/**
 * lc_session_get_last_route_decision:
 * @self: an #LcSession
 *
 * Returns the route decision from the most recent message processing,
 * or %NULL if routing was not active or no message has been processed.
 *
 * Returns: (transfer none) (nullable): the last route decision
 */
const LcRouteDecision *
lc_session_get_last_route_decision(LcSession *self);

/**
 * lc_session_set_last_route_decision:
 * @self: an #LcSession
 * @decision: (nullable): the route decision to store, or %NULL to clear
 *
 * Stores the route decision from the most recent routing pass.
 * The decision is deep-copied; the caller retains ownership of @decision.
 */
void
lc_session_set_last_route_decision(LcSession             *self,
                                   const LcRouteDecision *decision);

/**
 * lc_session_should_emit_debug_footer:
 * @self: an #LcSession
 *
 * Returns whether the session should append a routing debug footer to
 * outbound responses.  This is true iff all three conditions hold:
 *
 *   1. The session has a #LcRoutingConfig set.
 *   2. That config has debug_output enabled.
 *   3. The session has a recorded #LcRouteDecision from the last
 *      routing pass to describe in the footer.
 *
 * Pure function with no side effects -- intended for unit tests and
 * as the single source of truth for the footer-emission decision used
 * by the session dispatch pipeline.  The empty-response success path
 * (%LC_RESPONSE_CLASS_EMPTY_OK) and the text-response path both
 * consult this predicate so the two cannot drift apart.
 *
 * Returns: %TRUE if a debug footer should be emitted, %FALSE otherwise
 */
gboolean
lc_session_should_emit_debug_footer(LcSession *self);

/* ---- Last AI call metadata (OTel / observability) ---- */

/**
 * lc_session_get_last_ai_model:
 * @self: an #LcSession
 *
 * Returns the model that answered the last AI call, as the backend
 * reports it: a session set to `opus` reads `claude-opus-5-6` here.  A
 * backend that does not name one leaves the name it was run with, which
 * after model fallback is the fallback's, not the primary's.  Returns
 * %NULL if no call has been made yet.
 *
 * Returns: (transfer none) (nullable): the model string
 */
const gchar *lc_session_get_last_ai_model(LcSession *self);

/**
 * lc_session_get_last_asked_model:
 * @self: an #LcSession
 *
 * Returns the model name the last AI call was run with, which may be an
 * alias: what lc_session_get_last_ai_model() was asked for as.  A price
 * set in the configuration is set for this name.
 *
 * Returns: (transfer none) (nullable): the model string
 *
 * Since: 0.51.4
 */
const gchar *lc_session_get_last_asked_model(LcSession *self);

/**
 * lc_session_get_last_ai_provider:
 * @self: an #LcSession
 *
 * Returns the provider -- the backend, as lc_client_factory_type_name()
 * names it, e.g. "claude-code" or "opencode" -- that answered the last
 * AI call.  After a failover this is the fallback's backend.  Returns
 * %NULL if no call has been made yet.
 *
 * Returns: (transfer none) (nullable): the provider name
 *
 * Since: 0.30.0
 */
const gchar *lc_session_get_last_ai_provider(LcSession *self);

/**
 * lc_session_get_last_input_tokens:
 * @self: an #LcSession
 *
 * Returns the input token count from the last AI call, or 0 if
 * not available or no call has been made.
 *
 * Returns: the input token count
 */
gint lc_session_get_last_input_tokens(LcSession *self);

/**
 * lc_session_get_last_output_tokens:
 * @self: an #LcSession
 *
 * Returns the output token count from the last AI call, or 0 if
 * not available or no call has been made.
 *
 * Returns: the output token count
 */
gint lc_session_get_last_output_tokens(LcSession *self);

/**
 * lc_session_get_last_cost_micros:
 * @self: an #LcSession
 *
 * The cost of the last AI call in millionths of a US dollar, as the
 * provider itself reported it, or -1 when it reported none.
 *
 * Not derivable from the token counts above.  A CLI backend bills for
 * cache reads that never appear in @input_tokens, so a cost recomputed
 * from a price table is a floor rather than a figure -- and the gap
 * widens with the size of the context.
 *
 * Since: 0.26.0
 *
 * Returns: the cost in micro-dollars, or -1 if unknown
 */
gint64 lc_session_get_last_cost_micros(LcSession *self);

/**
 * lc_session_get_last_provider_total_micros:
 * @self: an #LcSession
 *
 * What the provider's own session had cost so far when the last AI call
 * ended, that call included, in millionths of a US dollar.  Claude Code
 * reports this running total and not the cost of a turn, so
 * lc_session_get_last_cost_micros() is -1 for it.  The step from the
 * previous total of the same provider session is the cost of the call:
 * see lc_database_add_token_usage_total().
 *
 * Since: 0.33.0
 *
 * Returns: the running total in micro-dollars, or -1 if not reported
 */
gint64 lc_session_get_last_provider_total_micros(LcSession *self);

/**
 * lc_session_get_last_provider_session:
 * @self: an #LcSession
 *
 * The provider session that lc_session_get_last_provider_total_micros()
 * belongs to: the CLI session id the client that ran the last call
 * holds.  %NULL when the client keeps no session, so each call starts a
 * new one.
 *
 * Since: 0.33.0
 *
 * Returns: (transfer none) (nullable): the CLI session id
 */
const gchar *lc_session_get_last_provider_session(LcSession *self);

/**
 * lc_session_get_last_stop_reason:
 * @self: an #LcSession
 *
 * Returns the #AiStopReason (cast to gint) from the last AI call.
 * Returns 0 (AI_STOP_REASON_NONE) if no call has been made.
 *
 * Returns: the stop reason as gint
 */
gint lc_session_get_last_stop_reason(LcSession *self);

/**
 * lc_session_get_last_refusal:
 * @self: an #LcSession
 * @reset_out: (out) (optional): when the failure says it lifts, as Unix
 *   seconds, or 0 when it does not say
 * @message_out: (out) (optional) (transfer none) (nullable): the
 *   failure's own words
 *
 * Why the last turn that ended could not be answered, when the reason
 * holds the whole account rather than this one turn: a usage or rate
 * limit, a login that is gone, a provider that is down.  Classified
 * with lc_failover_classify() whether or not the session has a failover
 * list, so an agent with none still knows.  A CLI that reports a
 * failure as a response rather than an error (Claude Code's "is_error"
 * result, %AI_STOP_REASON_ERROR) counts as failed.
 *
 * Set before #LcSession::turn-finished is emitted.
 *
 * Since: 0.30.16
 *
 * Returns: the reason, or %LC_FAILOVER_REASON_NONE when the turn was
 *   answered or failed for a reason of its own
 */
LcFailoverReason lc_session_get_last_refusal(LcSession    *self,
                                             gint64       *reset_out,
                                             const gchar **message_out);

/**
 * lc_session_get_last_turn_answered:
 * @self: an #LcSession
 *
 * Whether the last turn that ended was answered: no error, and no
 * response the CLI marked as one.
 *
 * Since: 0.30.16
 *
 * Returns: %TRUE when it was
 */
gboolean lc_session_get_last_turn_answered(LcSession *self);

/**
 * lc_session_get_last_turn_capped:
 * @self: an #LcSession
 *
 * Whether the last turn that ended has no answer because a Stop hook
 * refused every draft of it: ai.claude.refused_drafts is "drop", the
 * hook refused as many drafts in a row as the CLI allows, and the turn
 * was left with no text (ai_response_get_stop_hook_capped()).  %FALSE
 * when some text was accepted, when refused drafts are kept, and when
 * the turn failed.
 *
 * Read it on the main thread from the turn's completion callback; it is
 * the next turn's once that starts.
 *
 * Since: 0.46.2
 *
 * Returns: %TRUE when every draft was refused and nothing is left to send
 */
gboolean lc_session_get_last_turn_capped(LcSession *self);

/* =========================================================================
 * AI response classification
 *
 * The session dispatch path routes AiResponse objects into one of a small
 * number of buckets.  The classification is factored out into a pure
 * function so it can be unit-tested without running the full session
 * pipeline.
 * ========================================================================= */

/**
 * LcResponseClass:
 * @LC_RESPONSE_CLASS_INVALID: the response pointer is %NULL.  This is a
 *   contract violation by the AI client (it should always return either
 *   a non-%NULL #AiResponse or set a #GError).  Session code must surface
 *   this as an internal error rather than silently succeed.
 * @LC_RESPONSE_CLASS_TEXT: the response contains non-empty text content
 *   and should be dispatched normally to the outbound message pipeline.
 * @LC_RESPONSE_CLASS_TOOL_LOOP: the response has no text but does contain
 *   %AI_IS_TOOL_USE content blocks, indicating the AI is mid-agentic-loop
 *   and libreclaw is expected to execute the tool calls.  Session code
 *   returns a %NULL outbound message (success, no reply to user).
 * @LC_RESPONSE_CLASS_EMPTY_OK: the response has neither text nor tool_use
 *   blocks but carries a clean stop reason (%AI_STOP_REASON_END_TURN or
 *   %AI_STOP_REASON_TOOL_USE).  This happens legitimately with CLI
 *   providers such as claude-code --print, where tools have already been
 *   executed inside the subprocess and the final JSON carries no new
 *   output.  Session code treats this as a silent success.
 * @LC_RESPONSE_CLASS_EMPTY_FAIL: the response has neither text nor
 *   tool_use blocks AND the stop reason signals an abnormal termination
 *   (%AI_STOP_REASON_MAX_TOKENS, %AI_STOP_REASON_CONTENT_FILTER,
 *   %AI_STOP_REASON_ERROR, %AI_STOP_REASON_STOP_SEQUENCE, or
 *   %AI_STOP_REASON_NONE).  Session code surfaces this as an error so
 *   the user/operator can see that something went wrong.
 *
 * Classification for how the session dispatch path should treat an
 * #AiResponse.  Used by lc_session_classify_ai_response().
 */
typedef enum {
    LC_RESPONSE_CLASS_INVALID = 0,
    LC_RESPONSE_CLASS_TEXT,
    LC_RESPONSE_CLASS_TOOL_LOOP,
    LC_RESPONSE_CLASS_EMPTY_OK,
    LC_RESPONSE_CLASS_EMPTY_FAIL
} LcResponseClass;

/**
 * lc_session_classify_ai_response:
 * @response: (nullable): the #AiResponse to classify, may be %NULL
 * @response_text: (nullable): the text extracted from @response by
 *   ai_response_get_text(), or %NULL
 *
 * Classifies an AI response for dispatch handling.  Pure function with
 * no side effects -- intended for unit tests and as the single source
 * of truth for the dispatch decision inside the session pipeline.
 *
 * Returns: a #LcResponseClass describing how to handle the response
 */
LcResponseClass
lc_session_classify_ai_response(
    gpointer     response,       /* AiResponse * -- opaque to keep the */
                                 /* session header free of ai-glib deps */
    const gchar *response_text
);

/**
 * lc_session_is_non_answer_artifact:
 * @response_text: (nullable): an AI response body, as returned by
 *   ai_response_get_text() — may be %NULL
 *
 * Returns %TRUE when @response_text is a known degenerate non-answer
 * the model sometimes emits in place of an actual reply, most commonly
 * after an auto-compaction summarised the original question away:
 *
 *   - "No response requested"
 *   - "No response needed"
 *   - "No response required"
 *
 * Comparison is case-insensitive and ignores surrounding whitespace,
 * matching quotes around the whole text and a single trailing period
 * inside or outside them.  Only the whole text matches.  Pure function
 * with no side effects.
 *
 * A session never posts such text: matching content blocks and text
 * steps are left out of the reply, as are matching leading and trailing
 * paragraphs of a block.  A turn with nothing else is retried once, and
 * a second such answer is dropped.
 *
 * Returns: %TRUE if @response_text is a known non-answer artifact
 *
 * Since: 0.21.3
 */
gboolean
lc_session_is_non_answer_artifact(const gchar *response_text);

/**
 * lc_session_build_sender_header:
 * @channel_id: (nullable): the source channel id, e.g. "matrix" or a
 *   bridge id of the form "bridge:<key>:<seq>"
 * @sender_id: (nullable): the sender's unique id
 * @sender_name: (nullable): the sender's display name
 * @room_id: (nullable): the room/buffer id the message arrived in
 *
 * Builds the metadata header prepended to an inbound message body so
 * the model knows who is speaking and on which channel.
 *
 * Bridge channels (a @channel_id beginning with "bridge:") always get
 * a header naming the bridge id plus an inline reminder that the
 * bridge's tunnelled MCP tools are namespaced
 * "<bridge-id>__<endpoint>__<tool>", so the model can address the
 * right bridge when several are connected.  When @sender_id is %NULL
 * or empty the bridge id stands in as the sender.
 *
 * Other channels get a "[name: …]" header only when @sender_name is
 * non-%NULL; otherwise %NULL is returned so the caller forwards the
 * bare body.  Pure function with no side effects — intended for unit
 * tests and as the single source of truth for the inbound header.
 *
 * Returns: (transfer full) (nullable): a newly-allocated header
 *   string the caller must g_free(), or %NULL when no header applies
 *
 * Since: 0.22.0
 */
gchar *
lc_session_build_sender_header(const gchar *channel_id,
                               const gchar *sender_id,
                               const gchar *sender_name,
                               const gchar *room_id);

/**
 * lc_session_set_mcp_config_path:
 * @self: an #LcSession
 * @path: (nullable): path to an MCP server config, or %NULL to clear
 *
 * Makes the session's CLI client load extra MCP servers from @path, so
 * the spawned agent can call back into the running libreclaw instance.
 *
 * The path is re-applied automatically whenever the underlying client is
 * rebuilt (per-room provider overrides and smart routing rebuild it on
 * every message), so callers set this once per session rather than per
 * turn.
 *
 * Claude Code takes the file as `--mcp-config`.  Every other CLI gets
 * it, merged with `<workspace>/.mcp.json`, translated into the endpoint
 * dialect it accepts (codex `-c` lines, a grok TOML fragment, an opencode
 * config) -- see ai_mcp_config_endpoint_for().  A server a dialect cannot
 * carry is left out and logged by name.
 *
 * Since: 0.25.0
 */
void
lc_session_set_mcp_config_path(LcSession *self, const gchar *path);

/**
 * lc_session_set_config_dir:
 * @self: an #LcSession
 * @cli_type: a normalised CLI type ("claude-code", "codex-cli", ...)
 * @config_dir: (nullable): the account directory for that CLI, or %NULL
 *   for its default account
 *
 * Runs this session's @cli_type clients under a separate account, via
 * ai_cli_client_set_config_dir().  Keyed on the CLI type so a client
 * swapped to another CLI never inherits the wrong one's directory.  A CLI
 * that cannot take an account (cursor, antigravity) makes the next turn
 * fail with the reason instead of running on the default login.
 *
 * Since: 0.27.0
 */
void
lc_session_set_config_dir(LcSession   *self,
                          const gchar *cli_type,
                          const gchar *config_dir);

/**
 * lc_session_dup_setup_error:
 * @self: an #LcSession
 *
 * Why the current client could not be set up -- an account its CLI cannot
 * take, most often.  While this is set every turn fails with it.
 *
 * Returns: (transfer full) (nullable): a copy of the error, or %NULL
 *
 * Since: 0.27.0
 */
GError *
lc_session_dup_setup_error(LcSession *self);

/**
 * lc_session_set_claude_settings:
 * @self: an #LcSession
 * @settings: (nullable): a Claude settings file path or JSON string
 *
 * Extra settings for claude-code and claude-tmux clients -- hooks, most
 * often.  claude-tmux merges them with its own readiness hooks.
 *
 * Since: 0.27.0
 */
void
lc_session_set_claude_settings(LcSession   *self,
                               const gchar *settings);

/**
 * lc_session_get_mcp_config_path:
 * @self: an #LcSession
 *
 * Returns: (transfer none) (nullable): the configured path
 *
 * Since: 0.25.0
 */
const gchar *
lc_session_get_mcp_config_path(LcSession *self);

/**
 * lc_session_set_steps_enabled:
 * @self: an #LcSession
 * @enabled: whether to report the steps of a running turn
 *
 * Turns #LcSession::turn-step on or off for this session.
 *
 * Off by default, and deliberately not inferred.  Coalescing a token
 * stream costs something on every turn, and it buys nothing at all on a
 * channel whose far end cannot show a step without posting it into
 * somebody's conversation -- so the caller that knows what the channel
 * can do is the one that decides.
 */
void
lc_session_set_steps_enabled(LcSession *self, gboolean enabled);

/**
 * lc_session_get_steps_enabled:
 * @self: an #LcSession
 *
 * Returns: %TRUE if this session reports the steps of a running turn
 */
gboolean
lc_session_get_steps_enabled(LcSession *self);

/**
 * lc_session_set_client_config:
 * @self: an #LcSession
 * @config: (nullable): the config whose ai.tmux.*, ai.process_timeout_ms
 *   and ai.codex.transport tune this session's clients
 *
 * Applies lc_client_factory_apply_config() to the session's client, and
 * to every client it builds later.  While a turn runs the client is the
 * worker's, so the tuning waits for the turn boundary -- the same rule
 * as lc_session_set_model() and every other setter that reaches the
 * client.
 *
 * Since: 0.30.0
 */
void
lc_session_set_client_config(LcSession *self,
                             LcConfig  *config);

/**
 * lc_session_set_config_error:
 * @self: an #LcSession
 * @message: (nullable): why the configuration cannot run this session,
 *   or %NULL to clear it
 *
 * Makes every turn fail with %LC_ERROR_CONFIG_INVALID and @message
 * until cleared -- for a provider whose type libreclaw does not know,
 * which used to run on claude-code instead.
 *
 * Since: 0.30.0
 */
void
lc_session_set_config_error(LcSession   *self,
                            const gchar *message);

/**
 * lc_session_set_cli_command:
 * @self: an #LcSession
 * @cli_type: the canonical CLI type the command starts ("acp")
 * @command: (nullable): the command line, or %NULL to remove it
 *
 * The command a client of @cli_type is started from, applied to every
 * such client the session builds.  Only "acp" reads one: an Agent
 * Client Protocol agent is any program, so its command is configuration
 * (ai.command, ai.providers[].command).
 *
 * Since: 0.30.0
 */
void
lc_session_set_cli_command(LcSession   *self,
                           const gchar *cli_type,
                           const gchar *command);

/**
 * lc_session_set_steer_enabled:
 * @self: an #LcSession
 * @enabled: whether a message may be steered into this session's
 *   running turn
 *
 * Lets a message that asks (lc_inbound_message_set_steer()) be handed
 * to the turn already running instead of queued behind it.
 *
 * Off by default.  Turning it on makes every turn a streamed one --
 * only a streamed turn has anything to steer into -- and makes every
 * client the session builds steerable where that is a choice
 * (AiClaudeCodeClient:steerable, which keeps the CLI's stdin open for
 * the length of a streamed turn).  The caller that knows whether the
 * channel can ask is the one that decides, as with
 * lc_session_set_steps_enabled().
 *
 * Since: 0.30.0
 */
void
lc_session_set_steer_enabled(LcSession *self, gboolean enabled);

/**
 * lc_session_get_steer_enabled:
 * @self: an #LcSession
 *
 * Returns: %TRUE if this session may steer
 *
 * Since: 0.30.0
 */
gboolean
lc_session_get_steer_enabled(LcSession *self);

/**
 * lc_session_set_steer_journal:
 * @self: an #LcSession
 * @journal: (nullable): where steered messages are recorded
 *
 * The record that makes a steer happen once: a message whose id the
 * journal holds is answered with the outcome it had and not delivered
 * again.  Usually one per app, shared by every session.
 *
 * Since: 0.30.0
 */
void
lc_session_set_steer_journal(LcSession      *self,
                             LcSteerJournal *journal);

/**
 * lc_session_can_steer_now:
 * @self: an #LcSession
 *
 * Whether a message asking to steer would be handed to the running
 * turn now: the session steers, a turn is running, and the engine it
 * runs on can take input -- its process is up with its input channel
 * open, not still being prepared.  The engine may still refuse when
 * asked.
 *
 * Returns: %TRUE if a steer would be attempted
 *
 * Since: 0.30.0
 */
gboolean
lc_session_can_steer_now(LcSession *self);

/**
 * lc_session_login_key:
 * @cli_type: (nullable): the CLI type ("claude-code" when %NULL)
 * @config_dir: (nullable): the login's config directory, or %NULL for
 *   the CLI's default login
 *
 * The key a session keeps a CLI session id under: the CLI type and its
 * config directory.  A CLI session id means something only to the CLI
 * and login that issued it.  Opaque -- compare it, do not parse it.
 *
 * Returns: (transfer full): the login key
 *
 * Since: 0.31.0
 */
gchar *
lc_session_login_key(const gchar *cli_type,
                     const gchar *config_dir);

/**
 * lc_session_get_login:
 * @self: an #LcSession
 *
 * The login the session's current client is set up for, as
 * lc_session_login_key() builds it.
 *
 * Returns: (transfer none) (nullable): the login key
 *
 * Since: 0.31.0
 */
const gchar *
lc_session_get_login(LcSession *self);

/**
 * lc_session_set_fork_seed:
 * @self: an #LcSession
 * @login: the login @cli_session_id belongs to
 * @cli_session_id: the CLI session to copy
 *
 * Starts this session as a copy of another conversation.  The first
 * turn that runs on @login resumes @cli_session_id with
 * #AiCliClient:fork-session on, so the CLI makes a new session holding
 * all of it and leaves the original untouched; that turn's own id is
 * the copy's, and later turns resume the copy.
 *
 * Until a turn has made the copy, lc_session_get_ai_session_id() is
 * %NULL: the only id there is is the source's, which this session must
 * not save or resume without forking.  A turn that fails leaves the
 * fork to be tried again by the next one.  A client that cannot fork
 * drops the seed and starts fresh.  The seed lives in memory only.
 *
 * Since: 0.31.0
 */
void
lc_session_set_fork_seed(LcSession   *self,
                         const gchar *login,
                         const gchar *cli_session_id);

/**
 * lc_session_take_fork_seed:
 * @self: an #LcSession
 * @login: (out) (transfer full) (nullable): the seed's login
 * @cli_session_id: (out) (transfer full) (nullable): the seed's CLI
 *   session id
 *
 * Takes back a fork that has not been made yet -- one set and not yet
 * applied, or applied and not yet made by a successful turn -- so a
 * session leaving memory (parked) can hand it to its next incarnation.
 * Between turns only.
 *
 * Returns: %TRUE if there was one
 *
 * Since: 0.31.0
 */
gboolean
lc_session_take_fork_seed(LcSession  *self,
                          gchar     **login,
                          gchar     **cli_session_id);

/**
 * lc_session_has_fork_seed:
 * @self: an #LcSession
 *
 * Whether the session is a fork that has not been made yet.
 *
 * Returns: %TRUE if so
 *
 * Since: 0.31.0
 */
gboolean
lc_session_has_fork_seed(LcSession *self);

/**
 * lc_session_get_reply_part_turn:
 * @self: an #LcSession
 *
 * Which turn this is, counting from 1.  A live part carries the same
 * number.  Readable from the turn's completion callback: the next turn
 * has not started.
 *
 * Returns: the turn, or 0 before the first
 *
 * Since: 0.53.0
 */
guint lc_session_get_reply_part_turn(LcSession *self);

/**
 * lc_session_get_reply_part_run:
 * @self: an #LcSession
 *
 * Which CLI run of the current turn gave out the parts the reply is
 * cut against, counting from 1.
 *
 * Returns: the run, or 0 when this turn has not run
 *
 * Since: 0.53.0
 */
guint lc_session_get_reply_part_run(LcSession *self);

/**
 * lc_session_hold_reply_parts:
 * @self: an #LcSession
 *
 * The turn that just started must not give a part out early.  A reply
 * filter that would run on it was found at the start of the turn.
 * Called before the worker runs.
 *
 * Since: 0.53.0
 */
void lc_session_hold_reply_parts(LcSession *self);

G_END_DECLS
