/*
 * lc-app.h - Top-level application object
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

/* Use the owning namespace definition for introspection. */
#include <podomation.h>

#include "channel/lc-device-verifier.h"

#define LC_TYPE_APP (lc_app_get_type())

G_DECLARE_FINAL_TYPE(LcApp, lc_app, LC, APP, GObject)

/**
 * lc_app_new:
 * @config_path: filesystem path to the YAML configuration file
 *
 * Creates a new application instance. The configuration file at
 * @config_path is loaded during construction. Use lc_app_run() to
 * start the main loop.
 *
 * Returns: (transfer full): a new #LcApp
 */
LcApp *
lc_app_new(const gchar *config_path);

/**
 * lc_app_new_embedded:
 * @config_path: filesystem path to the YAML configuration file
 * @main_context: (transfer none) (nullable): the #GMainContext to
 *   attach event sources to, or %NULL for the default context
 * @shared_pod_engine: (transfer none) (nullable): an externally-owned
 *   #PodEngine to share, or %NULL to create one internally
 *
 * Creates an #LcApp in embedded mode for use inside a host process
 * (for example, cmacs) that owns the main loop.  Unlike lc_app_run(),
 * the embedded path does not block on g_main_loop_run() and does not
 * install UNIX signal handlers — the host is responsible for both.
 *
 * Use lc_app_start_embedded() to bring components up, and
 * lc_app_stop_embedded() to tear them down.
 *
 * Returns: (transfer full): a new #LcApp configured for embed mode
 *
 * Since: 0.18.0
 */
LcApp *
lc_app_new_embedded(const gchar  *config_path,
                    GMainContext *main_context,
                    PodEngine    *shared_pod_engine);

/**
 * lc_app_start_embedded:
 * @self: an #LcApp created via lc_app_new_embedded()
 * @error: (out) (optional): return location for a #GError
 *
 * Runs the full component-bringup sequence (config, managers,
 * channels, cron, plugins, podomation) and returns once setup is
 * complete.  Does not enter a main loop.
 *
 * Returns: %TRUE on success, %FALSE on fatal setup failure
 *
 * Since: 0.18.0
 */
gboolean
lc_app_start_embedded(LcApp *self, GError **error);

/**
 * lc_app_stop_embedded:
 * @self: an #LcApp created via lc_app_new_embedded()
 *
 * Tears down components brought up by lc_app_start_embedded().
 * Saves sessions synchronously before returning. The manager stays
 * alive; dispose saves again if the host drops the app later.
 *
 * Blocks until the running turns have ended, up to 4 seconds, and with
 * it the host's loop: a host that has other work uses
 * lc_app_stop_embedded_async().  Called while such a stop is pending, it
 * finishes that one, and the pending callbacks run: before it returns when
 * it is called from a callback of the loop their stop was asked on, else
 * from that loop.  Once the app is stopped it does nothing.  An answer
 * that is still being sent goes on being sent if the host keeps iterating.
 *
 * Since: 0.18.0
 */
void
lc_app_stop_embedded(LcApp *self);

/**
 * lc_app_stop_embedded_async:
 * @self: an #LcApp created via lc_app_new_embedded()
 * @callback: (nullable): called when the app is stopped
 * @user_data: data for @callback
 *
 * lc_app_stop_embedded() without the wait.  Before it returns, a turn
 * that had its answer has sent it, no other turn starts, the running ones
 * are cancelled (their CLIs and hooks are killed, and so are the hooks of
 * messages that had not reached a turn, which are dropped) and the
 * sessions are saved.  @callback runs when the turns are gone and the channels have
 * closed, or after 4 seconds, on the thread-default main context of this
 * call.  Call it on the thread that runs the app's main context, and keep
 * iterating that context until @callback has run; the stop holds a
 * reference to @self until then.
 *
 * While the stop is pending:
 *
 * - lc_app_stop_embedded_async() joins it, and lc_app_stop_embedded()
 *   finishes it now, blocking;
 * - @self may be unreferenced, and its getters called;
 * - lc_app_start_embedded() on @self is refused with
 *   %G_IO_ERROR_PENDING, and once it is stopped with %G_IO_ERROR_CLOSED:
 *   an app is started once;
 * - lc_app_start_embedded() on another #LcApp with the same configuration
 *   file is refused with %G_IO_ERROR_PENDING: this one still has the
 *   database and the session files, and may still have a CLI at work in
 *   the workspace.  Start it from @callback, or later.
 *
 * Messages on their way to a channel are waited for, within the limit.
 *
 * Since: 0.48.0
 */
void
lc_app_stop_embedded_async(
    LcApp               *self,
    GAsyncReadyCallback  callback,
    gpointer             user_data
);

/**
 * lc_app_stop_embedded_finish:
 * @self: an #LcApp
 * @result: what the callback of lc_app_stop_embedded_async() was given
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: %TRUE when nothing of the app's turns is left.  %FALSE with
 *   %G_IO_ERROR_TIMED_OUT when a turn was still running at the limit; the
 *   app is stopped then too.
 *
 * Since: 0.48.0
 */
gboolean
lc_app_stop_embedded_finish(
    LcApp         *self,
    GAsyncResult  *result,
    GError       **error
);

/**
 * lc_app_run:
 * @self: an #LcApp
 *
 * Starts the application main loop. This call blocks until
 * lc_app_quit() is called or a termination signal is received.
 * Channels are connected, the cron scheduler is started, and
 * inbound messages begin routing to sessions.
 *
 * Returns: an exit status code (0 on clean shutdown)
 */
gint
lc_app_run(LcApp *self);

/**
 * lc_app_quit:
 * @self: an #LcApp
 *
 * Requests a graceful shutdown of the application. All channels are
 * disconnected, the cron scheduler is stopped, and the main loop
 * exits. lc_app_run() will return shortly after this call. Sessions
 * are saved synchronously before the loop stops.
 */
void
lc_app_quit(LcApp *self);

/**
 * lc_app_skip_reply_context:
 * @body: message body that may contain a reply context prefix
 *
 * If @body begins with a reply context prefix of the form
 * "[reply to ...]\n\n", returns a pointer past the first "]\n\n".
 * That is a guess from content: a message whose channel stated its
 * quote's length must go through lc_app_skip_reply_context_of()
 * instead, since quoted text can contain "]\n\n" (VENTURE #707).
 * Otherwise returns @body unchanged. If @body is %NULL,
 * returns %NULL.
 *
 * The returned pointer points into the original @body string;
 * no allocation is performed.
 *
 * Returns: (transfer none): pointer past the reply prefix, or @body
 */
const gchar *
lc_app_skip_reply_context(const gchar *body);

/**
 * lc_app_skip_reply_context_of:
 * @msg: (nullable): an inbound message
 *
 * The body of @msg past its reply quote.  When the channel stated the
 * quote's length (lc_inbound_message_set_reply_context_length(), both
 * Matrix channels do) that length is used and the body is never searched:
 * the quote is somebody else's text and may contain "]\n\n" itself
 * (VENTURE #707).  Only for a message whose channel stated nothing does
 * this fall back to lc_app_skip_reply_context()'s parse -- text an API
 * caller, a bridge or a client typed in that form itself, where the
 * quote, if any, is the sender's own words.
 *
 * Returns: (transfer none) (nullable): a pointer into the body of @msg
 *
 * Since: 0.43.0
 */
const gchar *
lc_app_skip_reply_context_of(const LcInboundMessage *msg);

/**
 * lc_app_skip_mention_prefix:
 * @user_id: (nullable): the bot's fully-qualified Matrix user ID
 *   (e.g. "@bot:server.com"), or %NULL
 * @body: (nullable): message body that may begin with a bot mention
 *
 * If @body begins with @user_id (full), its @localpart portion
 * (the part before the first ":"), or the bare name (localpart
 * without the leading "@"), optionally followed by ":" and/or
 * whitespace, returns a pointer past that prefix.  Otherwise
 * returns @body unchanged.
 *
 * If @user_id or @body is %NULL, returns @body unchanged (or %NULL
 * when @body is %NULL).
 *
 * The returned pointer points into the original @body string; no
 * allocation is performed.
 *
 * Returns: (transfer none): pointer past the mention prefix, or @body
 */
const gchar *
lc_app_skip_mention_prefix(const gchar *user_id, const gchar *body);

/**
 * lc_app_parse_message_override:
 * @body: message body to scan for a $OVERRIDE directive; strip the reply
 *   context prefix first (lc_app_skip_reply_context()) to avoid matching
 *   quoted text from prior messages.
 * @stripped_body: (out): body with the $OVERRIDE(...) directive removed;
 *   text before and after are joined with surrounding whitespace trimmed.
 *   Only set when a non-NULL table is returned; caller owns the string.
 *
 * Scans @body for a "$OVERRIDE(key=val,...)" directive anywhere in the
 * text — it does not need to appear at position 0.  Keys and values are
 * trimmed of whitespace.
 *
 * Returns: (transfer full) (nullable): GHashTable of gchar*->gchar* pairs,
 *   or %NULL if the directive is absent or malformed.
 */
GHashTable *
lc_app_parse_message_override(const gchar *body, gchar **stripped_body);

/**
 * lc_app_error_to_user_message:
 * @error: (nullable): a #GError from message processing, or %NULL
 *
 * Maps a message-processing failure to the user-facing text that
 * should be delivered back to the originating room.
 *
 * - Intentional cancellation (%G_IO_ERROR_CANCELLED, from !stop /
 *   !kill), a turn of a task that has ended (%LC_ERROR_TASK_ENDED,
 *   since 0.32.3) and a %NULL @error all return %NULL: there is
 *   nothing to tell the user, and the caller drops these silently.
 * - A context-window-exceeded error returns a tailored, actionable
 *   message pointing the user at !new.
 * - Every other error becomes "Error: " and a fixed sentence for its
 *   kind: a used up or rate limit, a login that has expired, a provider
 *   that is down, a timeout, the daily budget, a full queue, and one for
 *   all others.  Nothing of the error's own message, which can hold a
 *   path or a piece of a prompt and is in the log (since 0.55.0).
 *
 * Returns: (transfer full) (nullable): a newly-allocated user-facing
 *   message, or %NULL if the failure should be dropped silently.
 */
gchar *
lc_app_error_to_user_message(const GError *error);

/* ------------------------------------------------------------------ */
/* Component accessors (for podomation and plugin integration)         */
/* ------------------------------------------------------------------ */

/**
 * lc_app_get_config:
 * @self: the instance to query
 *
 * Returns: (transfer none) (nullable): the borrowed value; valid while the instance is unchanged
 */
LcConfig *
lc_app_get_config(LcApp *self);

/**
 * lc_app_get_channel_manager:
 * @self: the instance to query
 *
 * Returns: (transfer none) (nullable): the borrowed value; valid while the instance is unchanged
 */
LcChannelManager *
lc_app_get_channel_manager(LcApp *self);

/**
 * lc_app_get_plugin_manager:
 * @self: the instance to query
 *
 * Returns: (transfer none) (nullable): the plugin manager, or %NULL
 *   when plugins are not enabled.  Valid while the instance is unchanged.
 *
 * Since: 0.53.0
 */
struct _LcPluginManager *
lc_app_get_plugin_manager(LcApp *self);

/**
 * lc_app_get_device_verifier:
 * @self: the instance to query
 *
 * The registered channel whose device people verify -- the matrix-glib
 * channel, when the libreclaw executable runs one with encryption --
 * or %NULL (VENTURE #595).  #LcApp::verification-changed reports its
 * flows; the clawtilla link carries them as `matrix.verification` and
 * the operator's answers as `matrix.verify` (docs/bridge.org).
 *
 * Returns: (transfer none) (nullable): the verifier, or %NULL
 *
 * Since: 0.42.0
 */
LcDeviceVerifier *
lc_app_get_device_verifier(LcApp *self);

/**
 * lc_app_get_session_manager:
 * @self: the instance to query
 *
 * Returns: (transfer none) (nullable): the borrowed value; valid while the instance is unchanged
 */
LcSessionManager *
lc_app_get_session_manager(LcApp *self);

/**
 * lc_app_get_cron_scheduler:
 * @self: the instance to query
 *
 * Returns: (transfer none) (nullable): the borrowed value; valid while the instance is unchanged
 */
LcCronScheduler *
lc_app_get_cron_scheduler(LcApp *self);

/**
 * lc_app_get_cost_budget:
 * @self: the instance to query
 *
 * Returns: (transfer none) (nullable): the borrowed value; valid while the instance is unchanged
 */
LcCostBudget *
lc_app_get_cost_budget(LcApp *self);

/**
 * lc_app_get_provider_health:
 * @self: the instance to query
 *
 * Returns: (transfer none) (nullable): the borrowed value; valid while the instance is unchanged
 */
LcProviderHealth *
lc_app_get_provider_health(LcApp *self);

/**
 * lc_app_subagent_verbs_text:
 * @markdown: %TRUE for markdown bullets (the bare `!subagent` reply),
 *   %FALSE for the plain indented form used by `!help`
 *
 * Renders the !subagent verb list.
 *
 * Both `!help` and the bare `!subagent` reply come from here, because
 * they used to be two hardcoded lists and drifted the moment a verb was
 * added -- 0.25.2 shipped `prompt` in one and not the other.
 *
 * Exported so both renderings can be asserted on; it is not part of the
 * embedding API.
 *
 * Returns: (transfer full): the rendered list, one verb per line
 *
 * Since: 0.25.3
 */
gchar *
lc_app_subagent_verbs_text(gboolean markdown);

/**
 * lc_app_subagent_report_text:
 * @job: the finished #LcSubagentJob
 * @output: (nullable): the job's captured output
 *
 * Formats the report posted back to the originating room: a status line
 * and the output in a fenced code block, truncated from the *front* when
 * long, because a failing job's error is at the end.
 *
 * The result is markdown. Delivery renders it with cmark -- Matrix only
 * emits formatted_body when an HTML body is supplied, so a caller that
 * skips that step shows the reader literal backticks.
 *
 * Exported for testing, not part of the embedding API.
 *
 * Returns: (transfer full): the markdown report
 *
 * Since: 0.25.5
 */
gchar *
lc_app_subagent_report_text(LcSubagentJob *job, const gchar *output);

G_END_DECLS
