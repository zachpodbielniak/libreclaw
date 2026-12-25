/*
 * lc-hooks.c - Boxed type for lifecycle hook configuration
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "hooks/lc-hooks-private.h"

#include <string.h>
#include <signal.h>
#include <stdio.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

/* Number of hook points in the LcHookPoint enum */
#define LC_HOOK_POINT_COUNT (11)

/*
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
	guint       timeout_seconds;   /* per command; 0 = no limit */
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

/*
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
	hooks->timeout_seconds  = LC_HOOKS_DEFAULT_TIMEOUT_SECONDS;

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

/*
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
	copy->timeout_seconds  = hooks->timeout_seconds;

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

/*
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

/*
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

/*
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

/*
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

/* ------------------------------------------------------------------ */
/* Timeout                                                             */
/* ------------------------------------------------------------------ */

/**
 * lc_hooks_set_timeout_seconds:
 * @hooks: an #LcHooks
 * @seconds: how long one hook command may run, or 0 for no limit
 *
 * Bounds each hook command.  A command still running after @seconds is
 * killed (its whole process group, so a pipeline or a backgrounded
 * child goes too) and counts as failed: its output is not used.
 *
 * Since: 0.43.1
 */
void
lc_hooks_set_timeout_seconds(
    LcHooks *hooks,
    guint    seconds
){
	g_return_if_fail(hooks != NULL);

	hooks->timeout_seconds = seconds;
}

/**
 * lc_hooks_get_timeout_seconds:
 * @hooks: an #LcHooks
 *
 * Returns: the per-command limit in seconds, 0 for none.  A new
 *   #LcHooks has %LC_HOOKS_DEFAULT_TIMEOUT_SECONDS.
 *
 * Since: 0.43.1
 */
guint
lc_hooks_get_timeout_seconds(const LcHooks *hooks)
{
	g_return_val_if_fail(hooks != NULL, 0);

	return hooks->timeout_seconds;
}

/* ------------------------------------------------------------------ */
/* Running one command                                                 */
/* ------------------------------------------------------------------ */

typedef struct {
	GSubprocess  *proc;
	GCancellable *cancellable;
	gchar        *stdout_buf;
	GError       *error;
	gboolean      done;
	gboolean      timed_out;
	gboolean      stopped;       /* the caller's cancellable */
} HookSpawn;

/* The hook's own process group: a deadline kills the pipeline it
 * started, not just the shell, or a grandchild holding stdout keeps the
 * read (and the worker) waiting after the deadline. */
static void
hook_child_setup(gpointer user_data)
{
	(void)user_data;
	(void)setpgid(0, 0);
	/* A process that exits takes the hook it waits for along.  The worker
	 * that forks it is the one that waits, so it does not end first. */
	(void)prctl(PR_SET_PDEATHSIG, SIGKILL);
}

static void
on_hook_communicated(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
	HookSpawn *hs = (HookSpawn *)user_data;

	(void)g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), res,
	                                           &hs->stdout_buf, NULL,
	                                           &hs->error);
	hs->done = TRUE;
}

/* The parent of @pid, or 0 when there is no telling. */
static pid_t
hook_parent_of(pid_t pid)
{
	g_autofree gchar *path = g_strdup_printf("/proc/%d/stat", (gint)pid);
	g_autofree gchar *text = NULL;
	const gchar *p;
	gchar state;
	gint parent = 0;

	if (!g_file_get_contents(path, &text, NULL, NULL))
		return 0;
	/* The name before it may hold anything, a ')' too. */
	p = strrchr(text, ')');
	if (p == NULL || sscanf(p + 1, " %c %d", &state, &parent) != 2)
		return 0;
	return (pid_t)parent;
}

/*
 * Handles on everything below @root, whichever session or process group it
 * put itself in.  A handle and not a number: what is killed later is then
 * the process that was looked at.  A process whose parent has ended is not
 * below anything any more, and is not found.
 */
static GArray *
hook_descendants(pid_t root)
{
	g_autoptr(GHashTable) below = g_hash_table_new(NULL, NULL);
	GArray *handles = g_array_new(FALSE, FALSE, sizeof(gint));
	gboolean found = TRUE;

	g_hash_table_add(below, GINT_TO_POINTER((gint)root));
	/* Until a look round finds nobody new: they start children too. */
	while (found) {
		g_autoptr(GDir) proc = g_dir_open("/proc", 0, NULL);
		const gchar *name;

		found = FALSE;
		while (proc != NULL && (name = g_dir_read_name(proc)) != NULL) {
			pid_t pid = (pid_t)g_ascii_strtoll(name, NULL, 10);
			pid_t parent;
			gint fd;

			if (pid <= 1 ||
			    g_hash_table_contains(below, GINT_TO_POINTER((gint)pid)))
				continue;
			parent = hook_parent_of(pid);
			if (parent <= 1 ||
			    !g_hash_table_contains(below,
			                           GINT_TO_POINTER((gint)parent)))
				continue;
			fd = (gint)syscall(SYS_pidfd_open, pid, 0);
			if (fd < 0)
				continue;
			/* Still that one, now that the handle holds it */
			if (hook_parent_of(pid) != parent) {
				close(fd);
				continue;
			}
			(void)syscall(SYS_pidfd_send_signal, fd, SIGSTOP, NULL, 0);
			g_hash_table_add(below, GINT_TO_POINTER((gint)pid));
			g_array_append_val(handles, fd);
			found = TRUE;
		}
	}
	return handles;
}

/* Ends the hook, everything in its group and everything below it, and the
 * wait for it. */
static void
hook_kill(HookSpawn *hs)
{
	const gchar *ident;

	ident = g_subprocess_get_identifier(hs->proc);
	if (ident != NULL) {
		gint64 pid;

		pid = g_ascii_strtoll(ident, NULL, 10);
		if (pid > 1) {
			g_autoptr(GArray) below = NULL;
			guint i;

			/* Held still first: a parent that ends in between hands its
			 * children to init, and they are nobody's then. */
			(void)kill(-(pid_t)pid, SIGSTOP);
			below = hook_descendants((pid_t)pid);
			(void)kill(-(pid_t)pid, SIGKILL);
			for (i = 0; i < below->len; i++) {
				gint fd = g_array_index(below, gint, i);

				(void)syscall(SYS_pidfd_send_signal, fd, SIGKILL,
				              NULL, 0);
				close(fd);
			}
		}
	}
	g_subprocess_force_exit(hs->proc);
	/* Killing the shell does not end the read while anything else
	 * still holds the pipe; cancelling it does. */
	g_cancellable_cancel(hs->cancellable);
}

static gboolean
on_hook_deadline(gpointer user_data)
{
	HookSpawn *hs = (HookSpawn *)user_data;

	hs->timed_out = TRUE;
	hook_kill(hs);

	return G_SOURCE_REMOVE;
}

static gboolean
on_hook_stopped(
    GCancellable *cancellable,
    gpointer      user_data
){
	HookSpawn *hs = (HookSpawn *)user_data;

	(void)cancellable;
	hs->stopped = TRUE;
	hook_kill(hs);

	return G_SOURCE_REMOVE;
}

/*
 * hook_spawn_one:
 *
 * Runs one hook command, `/bin/sh -c CMD`, with @envp, stdin at EOF and
 * stderr discarded, and waits for it -- on a main context of its own,
 * so the calling (worker) thread's waiting dispatches nothing of
 * anybody else's.  It replaced g_spawn_sync(), which had no deadline: a
 * hung hook held its worker, and when the hook ran on the main loop
 * (post_receive, the guardian hook; VENTURE #712) every channel with it.
 *
 * Returns: %TRUE when the command ran to a clean exit(0); its stdout in
 *   @stdout_out.  %FALSE with @error set when it could not start, timed
 *   out (G_IO_ERROR_TIMED_OUT), was stopped by @cancellable
 *   (G_IO_ERROR_CANCELLED) or exited otherwise (G_IO_ERROR_FAILED).
 */
static gboolean
hook_spawn_one(
    const gchar  *cmd,
    gchar       **envp,
    guint         timeout_seconds,
    GCancellable *cancellable,
    gchar       **stdout_out,
    GError      **error
){
	g_autoptr(GMainContext)        ctx = NULL;
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSource)             deadline = NULL;
	g_autoptr(GSource)             stop = NULL;
	const gchar                   *argv[] = { "/bin/sh", "-c", NULL, NULL };
	HookSpawn                      hs;
	gboolean                       ok = FALSE;

	*stdout_out = NULL;
	argv[2] = cmd;
	memset(&hs, 0, sizeof(hs));

	if (g_cancellable_set_error_if_cancelled(cancellable, error))
		return FALSE;

	ctx = g_main_context_new();
	g_main_context_push_thread_default(ctx);

	launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDIN_PIPE |
	                                     G_SUBPROCESS_FLAGS_STDOUT_PIPE |
	                                     G_SUBPROCESS_FLAGS_STDERR_SILENCE);
	g_subprocess_launcher_set_environ(launcher, envp);
	g_subprocess_launcher_set_child_setup(launcher, hook_child_setup,
	                                      NULL, NULL);

	hs.proc = g_subprocess_launcher_spawnv(launcher, argv, error);
	if (hs.proc == NULL)
		goto out;

	hs.cancellable = g_cancellable_new();
	g_subprocess_communicate_utf8_async(hs.proc, NULL, hs.cancellable,
	                                    on_hook_communicated, &hs);

	if (timeout_seconds > 0) {
		/* Milliseconds: g_timeout_source_new_seconds() may fire up to
		 * a second early. */
		deadline = g_timeout_source_new((guint)MIN(
		    (guint64)timeout_seconds * 1000, (guint64)G_MAXUINT));
		g_source_set_callback(deadline, on_hook_deadline, &hs, NULL);
		g_source_attach(deadline, ctx);
	}

	if (cancellable != NULL) {
		stop = g_cancellable_source_new(cancellable);
		g_source_set_callback(stop, G_SOURCE_FUNC(on_hook_stopped),
		                      &hs, NULL);
		g_source_attach(stop, ctx);
	}

	while (!hs.done)
		g_main_context_iteration(ctx, TRUE);

	if (stop != NULL)
		g_source_destroy(stop);

	if (deadline != NULL)
		g_source_destroy(deadline);

	/* Reap it before returning, so a killed hook is not left behind as
	 * a zombie the next spawn on this thread would find. */
	if (hs.timed_out || hs.error != NULL)
		g_subprocess_force_exit(hs.proc);
	(void)g_subprocess_wait(hs.proc, NULL, NULL);

	if (hs.stopped) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED,
		            "stopped with its turn");
	} else if (hs.timed_out) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
		            "killed after %u seconds", timeout_seconds);
	} else if (hs.error != NULL) {
		g_propagate_error(error, g_steal_pointer(&hs.error));
	} else if (!g_subprocess_get_successful(hs.proc)) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
		            "exited non-zero");
	} else {
		*stdout_out = g_steal_pointer(&hs.stdout_buf);
		ok = TRUE;
	}

out:
	g_clear_error(&hs.error);
	g_free(hs.stdout_buf);
	g_clear_object(&hs.cancellable);
	g_clear_object(&hs.proc);
	g_main_context_pop_thread_default(ctx);

	return ok;
}

/*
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
	return lc_hooks_run_cancellable(hooks, point, channel_id, room_id,
	                                sender_id, session_key, body,
	                                prev_tokens_str, curr_tokens_str,
	                                audio_path, audio_mime, NULL);
}

gchar *
lc_hooks_run_cancellable(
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
    const gchar   *audio_mime,
    GCancellable  *cancellable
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
		g_autofree gchar *stdout_buf = NULL;
		g_autoptr(GError) err = NULL;

		g_info("Hook [%s]: running: %s",
		       hook_point_name(point), *cmd);

		if (hook_spawn_one(*cmd, envp, hooks->timeout_seconds,
		                   cancellable, &stdout_buf, &err))
		{
			if (stdout_buf != NULL && stdout_buf[0] != '\0') {
				g_string_append(output, stdout_buf);
				g_string_append_c(output, '\n');
			}
		} else if (g_error_matches(err, G_IO_ERROR,
		                           G_IO_ERROR_FAILED)) {
			g_info("Hook [%s]: command exited non-zero: %s",
			       hook_point_name(point), *cmd);
		} else if (g_error_matches(err, G_IO_ERROR,
		                           G_IO_ERROR_CANCELLED)) {
			g_info("Hook [%s]: stopped: %s",
			       hook_point_name(point), *cmd);
			break;
		} else {
			g_warning("Hook [%s]: '%s': %s",
			          hook_point_name(point), *cmd,
			          err->message);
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
		g_autofree gchar *stdout_buf = NULL;
		g_autoptr(GError) err = NULL;

		result->total_count++;

		g_info("Hook [%s]: running: %s",
		       hook_point_name(point), *cmd);

		if (hook_spawn_one(*cmd, envp, hooks->timeout_seconds,
		                   NULL, &stdout_buf, &err))
		{
			if (stdout_buf != NULL && stdout_buf[0] != '\0') {
				g_string_append(output, stdout_buf);
				g_string_append_c(output, '\n');
			}
		} else {
			gboolean nonzero;

			nonzero = g_error_matches(err, G_IO_ERROR,
			                          G_IO_ERROR_FAILED);
			result->failed_count++;
			result->success = FALSE;
			if (result->first_error == NULL) {
				result->first_error = nonzero
				    ? g_strdup_printf(
				        "Hook [%s] command exited non-zero: %s",
				        hook_point_name(point), *cmd)
				    : g_strdup_printf(
				        "Hook [%s] '%s': %s",
				        hook_point_name(point), *cmd,
				        err->message);
			}
			g_warning("Hook [%s]: '%s': %s",
			          hook_point_name(point), *cmd,
			          nonzero ? "exited non-zero" : err->message);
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

	result = lc_hooks_run_cancellable(
	    d->hooks, d->point,
	    d->channel_id, d->room_id, d->sender_id,
	    d->session_key, d->body,
	    d->prev_tokens_str, d->curr_tokens_str,
	    d->audio_path, d->audio_mime, cancellable);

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
