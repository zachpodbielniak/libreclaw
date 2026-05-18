/*
 * lc-hooks.c - Boxed type for lifecycle hook configuration
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

#include <string.h>

/* Number of hook points in the LcHookPoint enum */
#define LC_HOOK_POINT_COUNT (11)

/**
 * _LcHooks:
 *
 * Private structure holding per-hook-point command arrays.
 *
 * @commands: global per-hook-point command arrays.  Each field is
 *   a %NULL-terminated string array (GStrv) or %NULL.
 * @channel_commands: optional per-channel overrides keyed by
 *   channel id.  Each value is a heap-allocated GStrv array of
 *   length %LC_HOOK_POINT_COUNT.  Lazily created.
 */
struct _LcHooks {
	GStrv       commands[LC_HOOK_POINT_COUNT];
	GHashTable *channel_commands;  /* gchar* (owned) -> GStrv[LC_HOOK_POINT_COUNT] (owned) */
};

/* Forward decls for the per-channel hashtable value layout. */
static GStrv *channel_block_new (void);
static void   channel_block_free(gpointer data);

G_DEFINE_BOXED_TYPE(LcHooks, lc_hooks,
                    lc_hooks_copy,
                    lc_hooks_free)

/* ------------------------------------------------------------------ */
/* Internal helpers                                                    */
/* ------------------------------------------------------------------ */

/**
 * hook_point_valid:
 * @point: a hook point value
 *
 * Validates that @point is within the valid range.
 *
 * Returns: %TRUE if valid
 */
static gboolean
hook_point_valid(LcHookPoint point)
{
	return (gint)point >= 0 && (gint)point < LC_HOOK_POINT_COUNT;
}

/**
 * hook_point_name:
 * @point: the hook point
 *
 * Returns a human-readable name for the hook point, used in
 * log messages and as the LC_HOOK_POINT environment variable value.
 *
 * Returns: (transfer none): a static string
 */
static const gchar *
hook_point_name(LcHookPoint point)
{
	switch (point) {
	case LC_HOOK_SESSION_START: return "session_start";
	case LC_HOOK_PRE_RECEIVE:   return "pre_receive";
	case LC_HOOK_POST_RECEIVE:  return "post_receive";
	case LC_HOOK_PRE_PROMPT:    return "pre_prompt";
	case LC_HOOK_POST_PROMPT:   return "post_prompt";
	case LC_HOOK_COMPACTION:    return "compaction";
	case LC_HOOK_PRE_STT:      return "pre_stt";
	case LC_HOOK_POST_STT:     return "post_stt";
	case LC_HOOK_PRE_TTS:      return "pre_tts";
	case LC_HOOK_POST_TTS:     return "post_tts";
	case LC_HOOK_GUARDIAN:     return "guardian";
	default:                    return "unknown";
	}
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

/**
 * lc_hooks_new:
 *
 * Creates a new empty #LcHooks with no commands configured for any
 * hook point.
 *
 * Returns: (transfer full): a new #LcHooks
 */
LcHooks *
lc_hooks_new(void)
{
	LcHooks *hooks;
	gint     i;

	hooks = g_slice_new0(LcHooks);
	for (i = 0; i < LC_HOOK_POINT_COUNT; i++)
		hooks->commands[i] = NULL;
	hooks->channel_commands = NULL;  /* lazily allocated */

	return hooks;
}

/* ------------------------------------------------------------------ */
/* Per-channel storage helpers                                         */
/* ------------------------------------------------------------------ */

/* A "channel block" is a heap-allocated array of GStrv, one slot per
 * hook point.  Wrapped in helpers so the hashtable's value_destroy
 * function can free both the array and its strings without the
 * caller worrying about layout. */
static GStrv *
channel_block_new(void)
{
	GStrv *block;
	gint   i;

	block = g_new0(GStrv, LC_HOOK_POINT_COUNT);
	for (i = 0; i < LC_HOOK_POINT_COUNT; i++)
		block[i] = NULL;
	return block;
}

static void
channel_block_free(gpointer data)
{
	GStrv *block = data;
	gint   i;

	if (block == NULL)
		return;
	for (i = 0; i < LC_HOOK_POINT_COUNT; i++)
		g_strfreev(block[i]);
	g_free(block);
}

/* Return the channel block for @channel_id, lazily creating both the
 * hashtable and the block if @create is TRUE and they're missing. */
static GStrv *
get_channel_block(LcHooks *hooks, const gchar *channel_id, gboolean create)
{
	GStrv *block;

	if (channel_id == NULL || channel_id[0] == '\0')
		return NULL;

	if (hooks->channel_commands == NULL)
	{
		if (!create)
			return NULL;
		hooks->channel_commands = g_hash_table_new_full(
		    g_str_hash, g_str_equal,
		    g_free,
		    channel_block_free);
	}

	block = g_hash_table_lookup(hooks->channel_commands, channel_id);
	if (block == NULL && create)
	{
		block = channel_block_new();
		g_hash_table_insert(hooks->channel_commands,
		                    g_strdup(channel_id), block);
	}
	return block;
}

/* Derive the channel TYPE from a per-instance id like "bridge:foo:1"
 * by returning the substring up to the first ':'.  Returns NULL if
 * there's no ':' (single-segment ids like "matrix" are looked up
 * directly).  Caller must g_free() the returned string. */
static gchar *
channel_type_from_id(const gchar *channel_id)
{
	const gchar *colon;

	if (channel_id == NULL)
		return NULL;
	colon = strchr(channel_id, ':');
	if (colon == NULL)
		return NULL;
	return g_strndup(channel_id, (gsize)(colon - channel_id));
}

/**
 * lc_hooks_copy:
 * @hooks: an #LcHooks
 *
 * Creates a deep copy of @hooks, including all command arrays.
 *
 * Returns: (transfer full): a new #LcHooks identical to @hooks
 */
LcHooks *
lc_hooks_copy(const LcHooks *hooks)
{
	LcHooks *copy;
	gint     i;

	g_return_val_if_fail(hooks != NULL, NULL);

	copy = g_slice_new0(LcHooks);
	for (i = 0; i < LC_HOOK_POINT_COUNT; i++)
		copy->commands[i] = g_strdupv(hooks->commands[i]);
	copy->channel_commands = NULL;

	if (hooks->channel_commands != NULL)
	{
		GHashTableIter it;
		gpointer       key, value;

		copy->channel_commands = g_hash_table_new_full(
		    g_str_hash, g_str_equal,
		    g_free,
		    channel_block_free);

		g_hash_table_iter_init(&it, hooks->channel_commands);
		while (g_hash_table_iter_next(&it, &key, &value))
		{
			GStrv *src_block = value;
			GStrv *dst_block = channel_block_new();
			gint   j;

			for (j = 0; j < LC_HOOK_POINT_COUNT; j++)
				dst_block[j] = g_strdupv(src_block[j]);

			g_hash_table_insert(copy->channel_commands,
			                    g_strdup(key), dst_block);
		}
	}

	return copy;
}

/**
 * lc_hooks_free:
 * @hooks: (nullable): an #LcHooks, or %NULL
 *
 * Frees all memory associated with @hooks. Safe to call with %NULL.
 */
void
lc_hooks_free(LcHooks *hooks)
{
	gint i;

	if (hooks == NULL)
		return;

	for (i = 0; i < LC_HOOK_POINT_COUNT; i++)
		g_strfreev(hooks->commands[i]);

	g_clear_pointer(&hooks->channel_commands, g_hash_table_unref);

	g_slice_free(LcHooks, hooks);
}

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
){
	g_return_val_if_fail(hooks != NULL, NULL);
	g_return_val_if_fail(hook_point_valid(point), NULL);

	return hooks->commands[point];
}

/**
 * lc_hooks_set_commands:
 * @hooks: an #LcHooks
 * @point: the hook point to configure
 * @commands: (nullable): a %NULL-terminated array of shell commands,
 *   or %NULL to clear
 *
 * Sets the list of shell commands for the given hook point. The
 * array is deep-copied.
 */
void
lc_hooks_set_commands(
    LcHooks     *hooks,
    LcHookPoint  point,
    GStrv        commands
){
	g_return_if_fail(hooks != NULL);
	g_return_if_fail(hook_point_valid(point));

	g_strfreev(hooks->commands[point]);
	hooks->commands[point] = g_strdupv(commands);
}

/**
 * lc_hooks_has_commands:
 * @hooks: an #LcHooks
 * @point: the hook point to check
 *
 * Checks whether any commands are registered for @point.
 *
 * Returns: %TRUE if at least one command is set
 */
gboolean
lc_hooks_has_commands(
    const LcHooks *hooks,
    LcHookPoint    point
){
	g_return_val_if_fail(hooks != NULL, FALSE);
	g_return_val_if_fail(hook_point_valid(point), FALSE);

	return hooks->commands[point] != NULL &&
	       hooks->commands[point][0] != NULL;
}

/* ------------------------------------------------------------------ */
/* Per-channel public API                                              */
/* ------------------------------------------------------------------ */

void
lc_hooks_set_channel_commands(
    LcHooks      *hooks,
    const gchar  *channel_id,
    LcHookPoint   point,
    GStrv         commands
){
	GStrv *block;

	g_return_if_fail(hooks != NULL);
	g_return_if_fail(channel_id != NULL && channel_id[0] != '\0');
	g_return_if_fail(hook_point_valid(point));

	block = get_channel_block(hooks, channel_id, TRUE);
	if (block == NULL)
		return;

	g_strfreev(block[point]);
	block[point] = g_strdupv(commands);
}

GStrv
lc_hooks_get_channel_commands(
    const LcHooks *hooks,
    const gchar   *channel_id,
    LcHookPoint    point
){
	GStrv *block;

	g_return_val_if_fail(hooks != NULL, NULL);
	g_return_val_if_fail(hook_point_valid(point), NULL);

	if (channel_id == NULL || hooks->channel_commands == NULL)
		return NULL;

	block = g_hash_table_lookup(hooks->channel_commands, channel_id);
	if (block == NULL)
		return NULL;

	return block[point];
}

GStrv
lc_hooks_resolve_commands(
    const LcHooks *hooks,
    const gchar   *channel_id,
    LcHookPoint    point
){
	GStrv  cmds;
	gchar *type;

	g_return_val_if_fail(hooks != NULL, NULL);
	g_return_val_if_fail(hook_point_valid(point), NULL);

	if (channel_id != NULL && hooks->channel_commands != NULL)
	{
		/* 1. Exact channel id match. */
		cmds = lc_hooks_get_channel_commands(hooks, channel_id, point);
		if (cmds != NULL && cmds[0] != NULL)
			return cmds;

		/* 2. Channel-TYPE match — substring before first ':'.
		 *    Matches bridge:foo:1 → "bridge", etc. */
		type = channel_type_from_id(channel_id);
		if (type != NULL)
		{
			cmds = lc_hooks_get_channel_commands(hooks, type, point);
			g_free(type);
			if (cmds != NULL && cmds[0] != NULL)
				return cmds;
		}
	}

	/* 3. Fall back to global. */
	if (hooks->commands[point] != NULL &&
	    hooks->commands[point][0] != NULL)
		return hooks->commands[point];

	return NULL;
}

gboolean
lc_hooks_has_commands_for_channel(
    const LcHooks *hooks,
    const gchar   *channel_id,
    LcHookPoint    point
){
	g_return_val_if_fail(hooks != NULL, FALSE);
	g_return_val_if_fail(hook_point_valid(point), FALSE);

	return lc_hooks_resolve_commands(hooks, channel_id, point) != NULL;
}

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
 *
 * Executes all commands registered for @point sequentially via
 * /bin/sh -c, passing context as LC_HOOK_* environment variables.
 * Commands that fail are logged but do not abort the sequence.
 *
 * This function blocks. Call from a worker thread only.
 *
 * Returns: (transfer full) (nullable): concatenated stdout, or %NULL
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
){
	GStrv    cmds;
	gchar  **cmd;
	GString *output;
	gchar  **envp;

	g_return_val_if_fail(hooks != NULL, NULL);
	g_return_val_if_fail(hook_point_valid(point), NULL);

	/* Channel-aware lookup with fallback to global commands.  See
	 * lc_hooks_resolve_commands() for the precedence rules. */
	cmds = lc_hooks_resolve_commands(hooks, channel_id, point);
	if (cmds == NULL)
		return NULL;

	/*
	 * Build the environment array. Start from the current process
	 * environment and append LC_HOOK_* variables.
	 *
	 * Security: filter out any LC_HOOK_* variables from the inherited
	 * environment before appending our own.  POSIX execve() does not
	 * deduplicate environment entries; glibc getenv() returns the FIRST
	 * match it finds in the envp array.  If the parent process (or a
	 * wrapper script) had LC_HOOK_BODY=attacker_value set before libreclaw
	 * started, that entry would appear first in the array and shadow the
	 * real message body we append below.  Stripping LC_HOOK_* from the
	 * inherited environment ensures that only values we set are visible to
	 * hook scripts, regardless of what the parent environment contained.
	 */
	{
		GPtrArray *env_builder;
		gchar    **inherited;
		gchar    **ep;

		env_builder = g_ptr_array_new();

		/* Copy inherited environment, skipping any LC_HOOK_* entries */
		inherited = g_get_environ();
		for (ep = inherited; *ep != NULL; ep++) {
			if (g_str_has_prefix(*ep, "LC_HOOK_"))
				continue; /* stripped — we set these ourselves below */
			g_ptr_array_add(env_builder, g_strdup(*ep));
		}
		g_strfreev(inherited);

		/* Add LC_HOOK_* variables */
		g_ptr_array_add(env_builder,
		    g_strdup_printf("LC_HOOK_POINT=%s", hook_point_name(point)));

		if (channel_id != NULL)
			g_ptr_array_add(env_builder,
			    g_strdup_printf("LC_HOOK_CHANNEL=%s", channel_id));

		if (room_id != NULL)
			g_ptr_array_add(env_builder,
			    g_strdup_printf("LC_HOOK_ROOM=%s", room_id));

		if (sender_id != NULL)
			g_ptr_array_add(env_builder,
			    g_strdup_printf("LC_HOOK_SENDER=%s", sender_id));

		if (session_key != NULL)
			g_ptr_array_add(env_builder,
			    g_strdup_printf("LC_HOOK_SESSION=%s", session_key));

		if (body != NULL)
			g_ptr_array_add(env_builder,
			    g_strdup_printf("LC_HOOK_BODY=%s", body));

		if (prev_tokens_str != NULL)
			g_ptr_array_add(env_builder,
			    g_strdup_printf("LC_HOOK_PREV_TOKENS=%s",
			                   prev_tokens_str));

		if (curr_tokens_str != NULL)
			g_ptr_array_add(env_builder,
			    g_strdup_printf("LC_HOOK_CURR_TOKENS=%s",
			                   curr_tokens_str));

		if (audio_path != NULL)
			g_ptr_array_add(env_builder,
			    g_strdup_printf("LC_HOOK_AUDIO_PATH=%s",
			                   audio_path));

		if (audio_mime != NULL)
			g_ptr_array_add(env_builder,
			    g_strdup_printf("LC_HOOK_AUDIO_MIME=%s",
			                   audio_mime));

		g_ptr_array_add(env_builder, NULL);  /* NULL-terminate */

		envp = (gchar **)g_ptr_array_free(env_builder, FALSE);
	}

	output = g_string_new(NULL);

	for (cmd = cmds; *cmd != NULL; cmd++) {
		gchar  *argv[] = { "/bin/sh", "-c", *cmd, NULL };
		gchar  *stdout_buf = NULL;
		gchar  *stderr_buf = NULL;
		gint    exit_status = 0;
		GError *err = NULL;

		g_info("Hook [%s]: running: %s",
		       hook_point_name(point), *cmd);

		if (g_spawn_sync(NULL,           /* working_directory */
		                 argv,
		                 envp,
		                 G_SPAWN_DEFAULT,
		                 NULL, NULL,      /* child_setup */
		                 &stdout_buf,
		                 &stderr_buf,
		                 &exit_status,
		                 &err))
		{
			gboolean ok;

			/*
			 * g_spawn_check_wait_status decodes the raw waitpid
			 * status and returns TRUE only for a clean exit(0).
			 */
			ok = g_spawn_check_wait_status(exit_status, NULL);

			if (ok && stdout_buf != NULL &&
			    stdout_buf[0] != '\0')
			{
				g_string_append(output, stdout_buf);
				g_string_append_c(output, '\n');
			} else if (!ok) {
				g_info("Hook [%s]: command exited non-zero: %s",
				       hook_point_name(point), *cmd);
			}
			g_free(stdout_buf);
			g_free(stderr_buf);
		} else {
			g_warning("Hook [%s]: failed to spawn '%s': %s",
			          hook_point_name(point), *cmd,
			          err->message);
			g_error_free(err);
		}
	}

	g_strfreev(envp);

	/* Return NULL if nothing was captured */
	if (output->len == 0) {
		g_string_free(output, TRUE);
		return NULL;
	}

	return g_string_free(output, FALSE);
}

/* ------------------------------------------------------------------ */
/* LcHookResult boxed type                                             */
/* ------------------------------------------------------------------ */

struct _LcHookResult {
	gchar    *output;
	gchar    *first_error;
	guint     total_count;
	guint     failed_count;
	gboolean  success;
};

LcHookResult *
lc_hook_result_copy(const LcHookResult *result)
{
	LcHookResult *copy;

	g_return_val_if_fail(result != NULL, NULL);

	copy = g_slice_new0(LcHookResult);
	copy->output       = g_strdup(result->output);
	copy->first_error  = g_strdup(result->first_error);
	copy->total_count  = result->total_count;
	copy->failed_count = result->failed_count;
	copy->success      = result->success;

	return copy;
}

void
lc_hook_result_free(LcHookResult *result)
{
	if (result == NULL)
		return;

	g_free(result->output);
	g_free(result->first_error);
	g_slice_free(LcHookResult, result);
}

G_DEFINE_BOXED_TYPE(LcHookResult, lc_hook_result,
                    lc_hook_result_copy,
                    lc_hook_result_free)

const gchar *
lc_hook_result_get_output(const LcHookResult *result)
{
	g_return_val_if_fail(result != NULL, NULL);
	return result->output;
}

gboolean
lc_hook_result_get_success(const LcHookResult *result)
{
	g_return_val_if_fail(result != NULL, FALSE);
	return result->success;
}

guint
lc_hook_result_get_total_count(const LcHookResult *result)
{
	g_return_val_if_fail(result != NULL, 0);
	return result->total_count;
}

guint
lc_hook_result_get_failed_count(const LcHookResult *result)
{
	g_return_val_if_fail(result != NULL, 0);
	return result->failed_count;
}

const gchar *
lc_hook_result_get_first_error(const LcHookResult *result)
{
	g_return_val_if_fail(result != NULL, NULL);
	return result->first_error;
}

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
)
{
	LcHookResult *result;
	GStrv         cmds;
	gchar       **cmd;
	GString      *output;
	gchar       **envp;

	result = g_slice_new0(LcHookResult);
	result->success = TRUE;

	if (hooks == NULL || !hook_point_valid(point))
		return result;

	/* Channel-aware resolution (exact id → type prefix → global). */
	cmds = lc_hooks_resolve_commands(hooks, channel_id, point);
	if (cmds == NULL)
		return result;

	/* Build environment (same logic as lc_hooks_run) */
	{
		GPtrArray *env_builder;
		gchar    **inherited;
		gchar    **ep;

		env_builder = g_ptr_array_new();

		inherited = g_get_environ();
		for (ep = inherited; *ep != NULL; ep++) {
			if (g_str_has_prefix(*ep, "LC_HOOK_"))
				continue;
			g_ptr_array_add(env_builder, g_strdup(*ep));
		}
		g_strfreev(inherited);

		g_ptr_array_add(env_builder,
		    g_strdup_printf("LC_HOOK_POINT=%s",
		                    hook_point_name(point)));
		if (channel_id != NULL)
			g_ptr_array_add(env_builder,
			    g_strdup_printf("LC_HOOK_CHANNEL=%s", channel_id));
		if (room_id != NULL)
			g_ptr_array_add(env_builder,
			    g_strdup_printf("LC_HOOK_ROOM=%s", room_id));
		if (sender_id != NULL)
			g_ptr_array_add(env_builder,
			    g_strdup_printf("LC_HOOK_SENDER=%s", sender_id));
		if (session_key != NULL)
			g_ptr_array_add(env_builder,
			    g_strdup_printf("LC_HOOK_SESSION=%s", session_key));
		if (body != NULL)
			g_ptr_array_add(env_builder,
			    g_strdup_printf("LC_HOOK_BODY=%s", body));
		if (prev_tokens_str != NULL)
			g_ptr_array_add(env_builder,
			    g_strdup_printf("LC_HOOK_PREV_TOKENS=%s",
			                   prev_tokens_str));
		if (curr_tokens_str != NULL)
			g_ptr_array_add(env_builder,
			    g_strdup_printf("LC_HOOK_CURR_TOKENS=%s",
			                   curr_tokens_str));
		if (audio_path != NULL)
			g_ptr_array_add(env_builder,
			    g_strdup_printf("LC_HOOK_AUDIO_PATH=%s",
			                   audio_path));
		if (audio_mime != NULL)
			g_ptr_array_add(env_builder,
			    g_strdup_printf("LC_HOOK_AUDIO_MIME=%s",
			                   audio_mime));

		g_ptr_array_add(env_builder, NULL);
		envp = (gchar **)g_ptr_array_free(env_builder, FALSE);
	}

	output = g_string_new(NULL);

	for (cmd = cmds; *cmd != NULL; cmd++) {
		gchar  *argv[] = { "/bin/sh", "-c", *cmd, NULL };
		gchar  *stdout_buf = NULL;
		gchar  *stderr_buf = NULL;
		gint    exit_status = 0;
		GError *err = NULL;

		result->total_count++;

		g_info("Hook [%s]: running: %s",
		       hook_point_name(point), *cmd);

		if (g_spawn_sync(NULL, argv, envp,
		                 G_SPAWN_DEFAULT,
		                 NULL, NULL,
		                 &stdout_buf, &stderr_buf,
		                 &exit_status, &err))
		{
			gboolean ok;

			ok = g_spawn_check_wait_status(exit_status, NULL);

			if (ok && stdout_buf != NULL &&
			    stdout_buf[0] != '\0')
			{
				g_string_append(output, stdout_buf);
				g_string_append_c(output, '\n');
			} else if (!ok) {
				result->failed_count++;
				result->success = FALSE;
				if (result->first_error == NULL) {
					result->first_error = g_strdup_printf(
					    "Hook [%s] command exited non-zero: %s",
					    hook_point_name(point), *cmd);
				}
				g_warning("Hook [%s]: command exited non-zero: %s",
				          hook_point_name(point), *cmd);
			}
			g_free(stdout_buf);
			g_free(stderr_buf);
		} else {
			result->failed_count++;
			result->success = FALSE;
			if (result->first_error == NULL) {
				result->first_error = g_strdup_printf(
				    "Hook [%s] spawn failed for '%s': %s",
				    hook_point_name(point), *cmd,
				    err->message);
			}
			g_warning("Hook [%s]: failed to spawn '%s': %s",
			          hook_point_name(point), *cmd,
			          err->message);
			g_error_free(err);
		}
	}

	g_strfreev(envp);

	if (output->len > 0)
		result->output = g_string_free(output, FALSE);
	else
		g_string_free(output, TRUE);

	return result;
}

/* ------------------------------------------------------------------ */
/* Async variant                                                       */
/* ------------------------------------------------------------------ */

typedef struct {
	LcHooks     *hooks;           /* deep copy, owned */
	LcHookPoint  point;
	gchar       *channel_id;
	gchar       *room_id;
	gchar       *sender_id;
	gchar       *session_key;
	gchar       *body;
	gchar       *prev_tokens_str;
	gchar       *curr_tokens_str;
	gchar       *audio_path;
	gchar       *audio_mime;
} HooksRunData;

static void
hooks_run_data_free(gpointer ptr)
{
	HooksRunData *d = (HooksRunData *)ptr;

	if (d == NULL)
		return;

	lc_hooks_free(d->hooks);
	g_free(d->channel_id);
	g_free(d->room_id);
	g_free(d->sender_id);
	g_free(d->session_key);
	g_free(d->body);
	g_free(d->prev_tokens_str);
	g_free(d->curr_tokens_str);
	g_free(d->audio_path);
	g_free(d->audio_mime);
	g_slice_free(HooksRunData, d);
}

static void
hooks_run_thread(
    GTask        *task,
    gpointer      source_obj,
    gpointer      task_data,
    GCancellable *cancellable
){
	HooksRunData *d = (HooksRunData *)task_data;
	gchar        *result;

	(void)source_obj;
	(void)cancellable;

	result = lc_hooks_run(
	    d->hooks, d->point,
	    d->channel_id, d->room_id, d->sender_id,
	    d->session_key, d->body,
	    d->prev_tokens_str, d->curr_tokens_str,
	    d->audio_path, d->audio_mime);

	g_task_return_pointer(task, result, g_free);
}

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
){
	GTask        *task;
	HooksRunData *d;

	d = g_slice_new0(HooksRunData);
	d->hooks           = lc_hooks_copy(hooks);
	d->point           = point;
	d->channel_id      = g_strdup(channel_id);
	d->room_id         = g_strdup(room_id);
	d->sender_id       = g_strdup(sender_id);
	d->session_key     = g_strdup(session_key);
	d->body            = g_strdup(body);
	d->prev_tokens_str = g_strdup(prev_tokens_str);
	d->curr_tokens_str = g_strdup(curr_tokens_str);
	d->audio_path      = g_strdup(audio_path);
	d->audio_mime      = g_strdup(audio_mime);

	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_task_data(task, d, hooks_run_data_free);
	g_task_run_in_thread(task, hooks_run_thread);
	g_object_unref(task);
}

gchar *
lc_hooks_run_finish(
    GAsyncResult  *result,
    GError       **error
){
	return (gchar *)g_task_propagate_pointer(G_TASK(result), error);
}
