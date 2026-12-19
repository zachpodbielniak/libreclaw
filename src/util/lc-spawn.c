/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * lc-spawn.c - Start a child process without forking on the main loop.
 * See lc-spawn.h.
 */

#include "lc-spawn.h"

typedef struct {
	GSubprocessLauncher *launcher;   /* owned */
	gchar              **argv;       /* owned */
	gchar               *stdin_buf;  /* owned, nullable */
	GAsyncReadyCallback  callback;
	LcSpawnFailedFunc    failed;
	gpointer             user_data;
} SpawnJob;

static gint stall_ms = 0;  /* atomic; the test seam */

static void
spawn_job_free(gpointer data)
{
	SpawnJob *job = (SpawnJob *)data;

	g_clear_object(&job->launcher);
	g_strfreev(job->argv);
	g_free(job->stdin_buf);
	g_slice_free(SpawnJob, job);
}

/* The worker: the fork and the wait for exec happen here. */
static void
spawn_thread(
    GTask        *task,
    gpointer      source_object,
    gpointer      task_data,
    GCancellable *cancellable
){
	SpawnJob    *job = (SpawnJob *)task_data;
	GSubprocess *proc;
	GError      *error = NULL;
	gint         stall;

	(void)source_object;
	(void)cancellable;

	stall = g_atomic_int_get(&stall_ms);
	if (stall > 0)
		g_usleep((gulong)stall * 1000);

	proc = g_subprocess_launcher_spawnv(job->launcher,
	                                    (const gchar * const *)job->argv,
	                                    &error);
	if (proc == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, proc, g_object_unref);
}

/* Back on the caller's context: carry on as the caller would have. */
static void
spawn_done(
    GObject      *source_object,
    GAsyncResult *result,
    gpointer      user_data
){
	SpawnJob         *job;
	g_autoptr(GSubprocess) proc = NULL;
	g_autoptr(GError) error = NULL;

	(void)source_object;
	(void)user_data;

	job  = (SpawnJob *)g_task_get_task_data(G_TASK(result));
	proc = (GSubprocess *)g_task_propagate_pointer(G_TASK(result), &error);
	if (proc == NULL) {
		job->failed(error, job->user_data);
		return;
	}

	g_subprocess_communicate_utf8_async(proc, job->stdin_buf, NULL,
	                                    job->callback, job->user_data);
}

void
lc_spawn_communicate_utf8_async(
    GSubprocessLauncher *launcher,
    GSubprocessFlags     flags,
    const gchar * const *argv,
    const gchar         *stdin_buf,
    GAsyncReadyCallback  callback,
    LcSpawnFailedFunc    failed,
    gpointer             user_data
){
	SpawnJob *job;
	GTask    *task;

	g_return_if_fail(argv != NULL && argv[0] != NULL);
	g_return_if_fail(callback != NULL && failed != NULL);

	job = g_slice_new0(SpawnJob);
	job->launcher  = (launcher != NULL) ? g_object_ref(launcher)
	                                    : g_subprocess_launcher_new(flags);
	job->argv      = g_strdupv((gchar **)argv);
	job->stdin_buf = g_strdup(stdin_buf);
	job->callback  = callback;
	job->failed    = failed;
	job->user_data = user_data;

	/* g_task_new() reports to the thread-default context of now. */
	task = g_task_new(NULL, NULL, spawn_done, NULL);
	g_task_set_source_tag(task, lc_spawn_communicate_utf8_async);
	g_task_set_task_data(task, job, spawn_job_free);
	g_task_run_in_thread(task, spawn_thread);
	g_object_unref(task);
}

void
lc_spawn_test_set_stall_ms(guint ms)
{
	g_atomic_int_set(&stall_ms, (gint)MIN(ms, (guint)G_MAXINT));
}
