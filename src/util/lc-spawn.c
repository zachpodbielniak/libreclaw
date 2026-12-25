/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * lc-spawn.c - Start a child process without forking on the main loop.
 * See lc-spawn.h.
 */

#define _GNU_SOURCE  /* memfd_create(), F_ADD_SEALS */
#include "lc-spawn.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <glib/gstdio.h>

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

/*
 * stdin_file_new:
 * @data: what the child reads on stdin
 * @error: where to say why not
 *
 * A file holding @data, positioned at its start, for the child's stdin
 * (VENTURE #882).  Piping it through g_subprocess_communicate() failed
 * the whole communicate with EPIPE -- stdout and all -- whenever the
 * child exited without reading its stdin, which every command that
 * reads only $LC_WEBHOOK_BODY or {{body}} does: deterministically for a
 * body over the 64 KiB pipe buffer, racily below it.  A file is never
 * written to the child, so the child may ignore it.  A sealed memfd
 * where the kernel has one, an unlinked temporary file otherwise.
 *
 * Returns: a file descriptor, or -1 with @error set
 */
static gint
stdin_file_new(
    const gchar  *data,
    GError      **error
){
	gsize  len;
	gsize  done;
	gint   fd;
	gint   saved;

	len = strlen(data);

	fd = memfd_create("lc-spawn-stdin", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	if (fd < 0) {
		g_autofree gchar *path = NULL;

		fd = g_file_open_tmp("lc-spawn-stdin-XXXXXX", &path, error);
		if (fd < 0)
			return -1;
		g_unlink(path);
	}

	/* write it all; a short write is not an error, an EINTR is a retry */
	done = 0;
	while (done < len) {
		gssize n = write(fd, data + done, len - done);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			saved = errno;
			g_set_error(error, G_IO_ERROR, g_io_error_from_errno(saved),
			            "writing the child's stdin: %s",
			            g_strerror(saved));
			close(fd);
			return -1;
		}
		done += (gsize)n;
	}

	if (lseek(fd, 0, SEEK_SET) < 0) {
		saved = errno;
		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(saved),
		            "rewinding the child's stdin: %s", g_strerror(saved));
		close(fd);
		return -1;
	}

	/* Read-only from here on; a temporary file has no seals to add. */
	(void)fcntl(fd, F_ADD_SEALS,
	            F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL);
	return fd;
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

	if (job->stdin_buf != NULL) {
		gint fd = stdin_file_new(job->stdin_buf, &error);

		if (fd < 0) {
			g_task_return_error(task, error);
			return;
		}
		/* the launcher owns the descriptor from here, and closes it */
		g_subprocess_launcher_take_stdin_fd(job->launcher, fd);
	}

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

	/* stdin, if any, is a file the child already holds */
	g_subprocess_communicate_utf8_async(proc, NULL, NULL,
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
	                                    : g_subprocess_launcher_new(
	                                          (stdin_buf != NULL)
	                                          ? (flags & ~G_SUBPROCESS_FLAGS_STDIN_PIPE)
	                                          : flags);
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

GSubprocessLauncher *
lc_spawn_source_launcher_new(const gchar *source_root)
{
	static const gchar * const elsewhere[] = {
		"GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE", "GIT_COMMON_DIR",
		"GIT_OBJECT_DIRECTORY", "GIT_ALTERNATE_OBJECT_DIRECTORIES",
		"GIT_NAMESPACE", "GIT_PREFIX"
	};
	GSubprocessLauncher *launcher;
	guint i;

	g_return_val_if_fail(source_root != NULL, NULL);

	launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
	                                     G_SUBPROCESS_FLAGS_STDERR_MERGE);
	g_subprocess_launcher_set_cwd(launcher, source_root);
	for (i = 0; i < G_N_ELEMENTS(elsewhere); i++)
		g_subprocess_launcher_unsetenv(launcher, elsewhere[i]);
	return launcher;
}

void
lc_spawn_test_set_stall_ms(guint ms)
{
	g_atomic_int_set(&stall_ms, (gint)MIN(ms, (guint)G_MAXINT));
}
