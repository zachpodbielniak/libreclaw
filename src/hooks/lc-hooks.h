/*
 * lc-hooks.h - Boxed type for lifecycle hook configuration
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

#define LC_TYPE_HOOKS (lc_hooks_get_type())

/**
 * LC_HOOKS_DEFAULT_TIMEOUT_SECONDS:
 *
 * How long one hook command may run before it is killed, unless
 * `hooks.timeout_seconds` (lc_hooks_set_timeout_seconds()) says
 * otherwise.
 *
 * Since: 0.43.1
 */
#define LC_HOOKS_DEFAULT_TIMEOUT_SECONDS (60)

GType lc_hooks_get_type(void) G_GNUC_CONST;

/**
 * LcHookPoint:
 * @LC_HOOK_SESSION_START: runs when a new AI session starts (not on resume).
 *   stdout is appended to the system prompt.
 * @LC_HOOK_PRE_RECEIVE: runs when a message arrives from a channel, before
 *   plugin filters. stdout is prepended to the message body.
 * @LC_HOOK_POST_RECEIVE: runs after plugin filters, before routing to the
 *   AI session. stdout is prepended to the message body.
 * @LC_HOOK_PRE_PROMPT: runs just before the AI chat call. stdout is
 *   prepended to the user message.
 * @LC_HOOK_POST_PROMPT: runs after the AI response is received. stdout is
 *   appended to the AI response.
 * @LC_HOOK_COMPACTION: runs when context window compaction is detected
 *   (input token count dropped between consecutive calls). stdout is
 *   discarded. Extra env: LC_HOOK_PREV_TOKENS, LC_HOOK_CURR_TOKENS.
 * @LC_HOOK_PRE_STT: runs before speech-to-text transcription.
 *   Extra env: LC_HOOK_AUDIO_PATH (temp file), LC_HOOK_AUDIO_MIME.
 *   stdout is ignored (use LcAudioFilter to modify data).
 * @LC_HOOK_POST_STT: runs after STT transcription.
 *   LC_HOOK_BODY contains the transcribed text. stdout replaces it
 *   (empty stdout = use original).
 * @LC_HOOK_PRE_TTS: runs before text-to-speech synthesis.
 *   LC_HOOK_BODY contains text to synthesize. stdout replaces it
 *   (empty stdout = use original).
 * @LC_HOOK_POST_TTS: runs after TTS synthesis.
 *   Extra env: LC_HOOK_AUDIO_PATH (temp file of synthesized audio).
 *   stdout is ignored.
 * @LC_HOOK_GUARDIAN: runs when the guardian middleware evaluates a message.
 *   LC_HOOK_BODY contains the message text. stdout is ignored.
 *
 * Identifies the lifecycle point at which a hook fires.
 */
typedef enum {
	LC_HOOK_SESSION_START,
	LC_HOOK_PRE_RECEIVE,
	LC_HOOK_POST_RECEIVE,
	LC_HOOK_PRE_PROMPT,
	LC_HOOK_POST_PROMPT,
	LC_HOOK_COMPACTION,
	LC_HOOK_PRE_STT,
	LC_HOOK_POST_STT,
	LC_HOOK_PRE_TTS,
	LC_HOOK_POST_TTS,
	LC_HOOK_GUARDIAN
} LcHookPoint;

/**
 * lc_hooks_new:
 *
 * Creates a new empty #LcHooks with no commands configured for any
 * hook point.
 *
 * Returns: (transfer full): a new #LcHooks
 */
LcHooks *
lc_hooks_new(void);

/**
 * lc_hooks_copy:
 * @hooks: an #LcHooks
 *
 * Creates a deep copy of @hooks, including all command arrays.
 *
 * Returns: (transfer full): a copy of @hooks
 */
LcHooks *
lc_hooks_copy(const LcHooks *hooks);

/**
 * lc_hooks_free:
 * @hooks: (nullable): an #LcHooks, or %NULL
 *
 * Frees the memory associated with @hooks. If @hooks is %NULL, this
 * function does nothing.
 */
void
lc_hooks_free(LcHooks *hooks);

/**
 * lc_hooks_get_commands:
 * @hooks: an #LcHooks
 * @point: the hook point to query
 *
 * Returns the list of shell commands registered for @point.
 *
 * Returns: (transfer none) (nullable): a %NULL-terminated string array,
 *   or %NULL if no commands are set for this point
 */
GStrv
lc_hooks_get_commands(
    const LcHooks *hooks,
    LcHookPoint    point
);

/**
 * lc_hooks_set_commands:
 * @hooks: an #LcHooks
 * @point: the hook point to configure
 * @commands: (nullable): a %NULL-terminated array of shell commands,
 *   or %NULL to clear
 *
 * Sets the list of shell commands for the given hook point. The
 * array is deep-copied. Passing %NULL clears the commands for
 * that point.
 */
void
lc_hooks_set_commands(
    LcHooks     *hooks,
    LcHookPoint  point,
    GStrv        commands
);

/**
 * lc_hooks_has_commands:
 * @hooks: an #LcHooks
 * @point: the hook point to check
 *
 * Checks whether any commands are registered for @point at the
 * global scope.  Does NOT consider per-channel-scoped commands;
 * use lc_hooks_has_commands_for_channel() for that.
 *
 * Returns: %TRUE if at least one global command is set
 */
gboolean
lc_hooks_has_commands(
    const LcHooks *hooks,
    LcHookPoint    point
);

/* -------------------------------------------------------------- */
/* Per-channel hook configuration                                  */
/* -------------------------------------------------------------- */

/**
 * lc_hooks_set_channel_commands:
 * @hooks: an #LcHooks
 * @channel_id: the channel id (e.g. "matrix", "local", "email",
 *   "cmacs", "webhook", or "bridge" — the bridge entry matches any
 *   per-connection bridge id starting with "bridge:")
 * @point: the hook point to configure
 * @commands: (nullable): a %NULL-terminated array of shell commands,
 *   or %NULL to clear the channel-specific override for @point
 *
 * Registers commands that fire only when the message originates on
 * channel @channel_id.  Channel-specific commands fully replace the
 * global commands for that (channel, point) combination — there's
 * no auto-merge.  To run both globals and channel-specific, copy the
 * global commands into the channel block explicitly.
 *
 * Channel id resolution (used by lc_hooks_resolve_commands()):
 * 1. exact match on @channel_id, then
 * 2. the substring up to the first @:@ (so a key of "bridge" matches
 *    any per-connection id like "bridge:cmacs-zach:1"), then
 * 3. fall back to the global commands array.
 *
 * Since: 0.21.0
 */
void
lc_hooks_set_channel_commands(
    LcHooks      *hooks,
    const gchar  *channel_id,
    LcHookPoint   point,
    GStrv         commands
);

/**
 * lc_hooks_get_channel_commands:
 * @hooks: an #LcHooks
 * @channel_id: the channel id (no fallback applied)
 * @point: the hook point to query
 *
 * Returns the channel-specific commands for the exact channel_id +
 * point combination, without falling back to the global commands.
 * Use lc_hooks_resolve_commands() if you want the fallback chain.
 *
 * Since: 0.21.0
 * Returns: (transfer none) (nullable): the channel-specific commands,
 *   or %NULL if no override is set
 */
GStrv
lc_hooks_get_channel_commands(
    const LcHooks *hooks,
    const gchar   *channel_id,
    LcHookPoint    point
);

/**
 * lc_hooks_resolve_commands:
 * @hooks: an #LcHooks
 * @channel_id: (nullable): the channel id to resolve against, or
 *   %NULL to consult only the global commands
 * @point: the hook point
 *
 * Returns the commands that should actually run for @point in the
 * context of @channel_id.  Lookup order: exact channel id, then the
 * channel-type prefix before the first @:@, then global.
 *
 * Since: 0.21.0
 * Returns: (transfer none) (nullable): the resolved commands,
 *   or %NULL if neither channel nor global has any
 */
GStrv
lc_hooks_resolve_commands(
    const LcHooks *hooks,
    const gchar   *channel_id,
    LcHookPoint    point
);

/**
 * lc_hooks_has_commands_for_channel:
 * @hooks: an #LcHooks
 * @channel_id: (nullable): the channel id to consider, or %NULL
 * @point: the hook point
 *
 * Channel-aware variant of lc_hooks_has_commands().  Returns %TRUE
 * if either a per-channel override OR (in the absence of one) the
 * global commands have at least one entry for @point.
 *
 * Since: 0.21.0
 * Returns: %TRUE if any command will run
 */
gboolean
lc_hooks_has_commands_for_channel(
    const LcHooks *hooks,
    const gchar   *channel_id,
    LcHookPoint    point
);

void
lc_hooks_set_timeout_seconds(
    LcHooks *hooks,
    guint    seconds
);

guint
lc_hooks_get_timeout_seconds(const LcHooks *hooks);

/**
 * lc_hooks_run:
 * @hooks: an #LcHooks
 * @point: the hook point to execute
 * @channel_id: (nullable): LC_HOOK_CHANNEL env var value
 * @room_id: (nullable): LC_HOOK_ROOM env var value
 * @sender_id: (nullable): LC_HOOK_SENDER env var value
 * @session_key: (nullable): LC_HOOK_SESSION env var value
 * @body: (nullable): LC_HOOK_BODY env var value
 * @prev_tokens_str: (nullable): LC_HOOK_PREV_TOKENS env var value.
 *   Only meaningful for %LC_HOOK_COMPACTION.
 * @curr_tokens_str: (nullable): LC_HOOK_CURR_TOKENS env var value.
 *   Only meaningful for %LC_HOOK_COMPACTION.
 * @audio_path: (nullable): LC_HOOK_AUDIO_PATH env var value.
 *   Only meaningful for %LC_HOOK_PRE_STT and %LC_HOOK_POST_TTS.
 * @audio_mime: (nullable): LC_HOOK_AUDIO_MIME env var value.
 *   Only meaningful for %LC_HOOK_PRE_STT.
 *
 * Executes all commands registered for @point sequentially via
 * /bin/sh -c, passing context as LC_HOOK_* environment variables.
 * Each command's stdout is captured and concatenated. Commands that
 * fail (non-zero exit, spawn error, or still running after
 * lc_hooks_get_timeout_seconds(), when they are killed with their
 * process group) are logged but do not abort the remaining commands.
 * stdin is at end of file and stderr is discarded.
 *
 * This function blocks and must be called from a worker thread
 * (e.g. inside a GTask thread func), or through lc_hooks_run_async().
 *
 * Returns: (transfer full) (nullable): the concatenated stdout of
 *   all commands, or %NULL if no commands ran or all produced
 *   empty output
 */
gchar *
lc_hooks_run(
    const LcHooks *hooks,
    LcHookPoint    point,
    const gchar   *channel_id,
    const gchar   *room_id,
    const gchar   *sender_id,
    const gchar   *session_key,
    const gchar   *body,
    const gchar   *prev_tokens_str,
    const gchar   *curr_tokens_str,
    const gchar   *audio_path,
    const gchar   *audio_mime
);

/**
 * lc_hooks_run_async:
 * @hooks: an #LcHooks (deep-copied internally for thread safety)
 * @point: the hook point to execute
 * @channel_id: (nullable): LC_HOOK_CHANNEL env var value
 * @room_id: (nullable): LC_HOOK_ROOM env var value
 * @sender_id: (nullable): LC_HOOK_SENDER env var value
 * @session_key: (nullable): LC_HOOK_SESSION env var value
 * @body: (nullable): LC_HOOK_BODY env var value
 * @prev_tokens_str: (nullable): LC_HOOK_PREV_TOKENS env var value
 * @curr_tokens_str: (nullable): LC_HOOK_CURR_TOKENS env var value
 * @audio_path: (nullable): LC_HOOK_AUDIO_PATH env var value
 * @audio_mime: (nullable): LC_HOOK_AUDIO_MIME env var value
 * @cancellable: (nullable): a #GCancellable; since 0.48.0 it also kills
 *   the command that is running, with its process group
 * @callback: callback to invoke on the main thread when done
 * @user_data: data for @callback
 *
 * Asynchronous variant of lc_hooks_run(). Dispatches the blocking
 * hook execution to a GLib thread-pool worker. All string parameters
 * are deep-copied. Retrieve the result with lc_hooks_run_finish().
 */
void
lc_hooks_run_async(
    const LcHooks       *hooks,
    LcHookPoint          point,
    const gchar         *channel_id,
    const gchar         *room_id,
    const gchar         *sender_id,
    const gchar         *session_key,
    const gchar         *body,
    const gchar         *prev_tokens_str,
    const gchar         *curr_tokens_str,
    const gchar         *audio_path,
    const gchar         *audio_mime,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
);

/**
 * lc_hooks_run_finish:
 * @result: the #GAsyncResult from the callback
 * @error: (out) (optional): return location for error
 *
 * Retrieves the result of lc_hooks_run_async().
 *
 * Returns: (transfer full) (nullable): concatenated stdout, or %NULL
 */
gchar *
lc_hooks_run_finish(
    GAsyncResult  *result,
    GError       **error
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcHooks, lc_hooks_free)

/* ------------------------------------------------------------------ */
/* LcHookResult - execution result with error details                  */
/* ------------------------------------------------------------------ */

#define LC_TYPE_HOOK_RESULT (lc_hook_result_get_type())

GType lc_hook_result_get_type(void) G_GNUC_CONST;

/**
 * lc_hook_result_copy:
 * @result: an #LcHookResult
 *
 * Deep-copies @result.
 *
 * Returns: (transfer full): a new #LcHookResult
 */
LcHookResult *lc_hook_result_copy(const LcHookResult *result);

/**
 * lc_hook_result_free:
 * @result: (nullable): an #LcHookResult, or %NULL
 *
 * Frees @result.
 */
void lc_hook_result_free(LcHookResult *result);

/**
 * lc_hook_result_get_output:
 * @result: an #LcHookResult
 *
 * Returns: (transfer none) (nullable): concatenated stdout from all
 *   commands, or %NULL if no output
 */
const gchar *lc_hook_result_get_output(const LcHookResult *result);

/**
 * lc_hook_result_get_success:
 * @result: an #LcHookResult
 *
 * Returns: %TRUE if all commands succeeded (exit 0)
 */
gboolean lc_hook_result_get_success(const LcHookResult *result);

/**
 * lc_hook_result_get_total_count:
 * @result: an #LcHookResult
 *
 * Returns: total number of commands that ran
 */
guint lc_hook_result_get_total_count(const LcHookResult *result);

/**
 * lc_hook_result_get_failed_count:
 * @result: an #LcHookResult
 *
 * Returns: number of commands that failed (non-zero exit or spawn error)
 */
guint lc_hook_result_get_failed_count(const LcHookResult *result);

/**
 * lc_hook_result_get_first_error:
 * @result: an #LcHookResult
 *
 * Returns: (transfer none) (nullable): the first error message, or %NULL
 */
const gchar *lc_hook_result_get_first_error(const LcHookResult *result);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcHookResult, lc_hook_result_free)

/**
 * lc_hooks_run_with_result:
 * @hooks: an #LcHooks
 * @point: the hook point to execute
 * @channel_id: (nullable): LC_HOOK_CHANNEL env var value
 * @room_id: (nullable): LC_HOOK_ROOM env var value
 * @sender_id: (nullable): LC_HOOK_SENDER env var value
 * @session_key: (nullable): LC_HOOK_SESSION env var value
 * @body: (nullable): LC_HOOK_BODY env var value
 * @prev_tokens_str: (nullable): LC_HOOK_PREV_TOKENS env var value
 * @curr_tokens_str: (nullable): LC_HOOK_CURR_TOKENS env var value
 * @audio_path: (nullable): LC_HOOK_AUDIO_PATH env var value
 * @audio_mime: (nullable): LC_HOOK_AUDIO_MIME env var value
 *
 * Like lc_hooks_run(), but returns a full #LcHookResult with error
 * details instead of just the stdout output.
 *
 * Returns: (transfer full): an #LcHookResult
 */
LcHookResult *
lc_hooks_run_with_result(
    const LcHooks *hooks,
    LcHookPoint    point,
    const gchar   *channel_id,
    const gchar   *room_id,
    const gchar   *sender_id,
    const gchar   *session_key,
    const gchar   *body,
    const gchar   *prev_tokens_str,
    const gchar   *curr_tokens_str,
    const gchar   *audio_path,
    const gchar   *audio_mime
);

G_END_DECLS
