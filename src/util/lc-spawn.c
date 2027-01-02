/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * lc-spawn.c - Start a child process without forking on the main loop.
 * See lc-spawn.h.
 */

#define _GNU_SOURCE  /* memfd_create(), F_ADD_SEALS, splice() */
#include "lc-spawn.h"
#include "lc-output.h"

#include <errno.h>
#include <fcntl.h>
#include <gio/gunixinputstream.h>
#include <poll.h>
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

/* ── A child's output, up to a limit (VENTURE #1178) ─────────────── */

typedef struct {
	gchar  *what;
	gchar **argv;
	gsize   max_bytes;
} CaptureJob;

static void
capture_job_free(gpointer data)
{
	CaptureJob *job = data;

	g_free(job->what);
	g_strfreev(job->argv);
	g_free(job);
}

void
lc_spawn_output_free(LcSpawnOutput *self)
{
	if (self == NULL)
		return;

	g_free(self->text);
	g_free(self);
}

/*
 * The output of the child until it closes it: the first bytes into @kept,
 * the rest from the pipe to @nowhere, which copies nothing out of the
 * kernel.  @fd does not block, as GSubprocess made it.
 */
static gboolean
capture_read(
	const CaptureJob  *job,
	gint               fd,
	gint               nowhere,
	GString           *kept,
	gboolean          *cut,
	GError           **error
){
	struct pollfd ready = { fd, POLLIN, 0 };
	gchar chunk[4096];

	for (;;) {
		gsize  room = job->max_bytes - kept->len;
		gssize n;

		if (room > 0)
			n = read(fd, chunk, MIN(room, sizeof chunk));
		else
			n = splice(fd, NULL, nowhere, NULL, 1 << 20, 0);

		if (n == 0)
			return TRUE;
		if (n > 0 && room > 0) {
			g_string_append_len(kept, chunk, n);
		} else if (n > 0 && !*cut) {
			*cut = TRUE;
			g_message("%s: it wrote more than %" G_GSIZE_FORMAT
			          " bytes; the rest is not read", job->what,
			          job->max_bytes);
		} else if (n < 0 && errno == EAGAIN) {
			(void)poll(&ready, 1, -1);
		} else if (n < 0 && errno != EINTR) {
			gint saved = errno;

			g_set_error(error, G_IO_ERROR,
			            g_io_error_from_errno(saved),
			            "reading its output: %s",
			            g_strerror(saved));
			return FALSE;
		}
	}
}

static LcSpawnOutput *
capture_run(const CaptureJob *job, GError **error)
{
	g_autoptr(GSubprocess) proc = NULL;
	g_autoptr(GString) kept = NULL;
	LcSpawnOutput *output;
	gboolean cut = FALSE;
	gboolean read_all;
	gint nowhere;

	proc = g_subprocess_newv((const gchar * const *)job->argv,
	                         G_SUBPROCESS_FLAGS_STDOUT_PIPE |
	                         G_SUBPROCESS_FLAGS_STDERR_MERGE, error);
	if (proc == NULL)
		return NULL;

	kept = g_string_new(NULL);
	nowhere = open("/dev/null", O_WRONLY | O_CLOEXEC);
	read_all = capture_read(job, g_unix_input_stream_get_fd(
		G_UNIX_INPUT_STREAM(g_subprocess_get_stdout_pipe(proc))),
		nowhere, kept, &cut, error);
	if (nowhere >= 0)
		close(nowhere);
	if (!read_all || !g_subprocess_wait(proc, NULL, error))
		return NULL;

	output = g_new0(LcSpawnOutput, 1);
	output->text = lc_output_head(kept->str, kept->len, job->max_bytes,
	                              &cut);
	output->cut = cut;
	output->successful = g_subprocess_get_successful(proc);
	return output;
}

static gpointer
capture_thread(gpointer data)
{
	g_autoptr(GTask) task = data;
	LcSpawnOutput *output;
	GError *error = NULL;
	gint stall;

	stall = g_atomic_int_get(&stall_ms);
	if (stall > 0)
		g_usleep((gulong)stall * 1000);

	output = capture_run(g_task_get_task_data(task), &error);
	if (output == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, output,
		                      (GDestroyNotify)lc_spawn_output_free);
	return NULL;
}

void
lc_spawn_capture_async(
	const gchar         *what,
	const gchar * const *argv,
	gsize                max_bytes,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	CaptureJob *job;
	GTask      *task;
	GThread    *thread;
	GError     *error = NULL;

	g_return_if_fail(what != NULL && argv != NULL && argv[0] != NULL);

	job = g_new0(CaptureJob, 1);
	job->what      = g_strdup(what);
	job->argv      = g_strdupv((gchar **)argv);
	job->max_bytes = max_bytes;

	task = g_task_new(NULL, NULL, callback, user_data);
	g_task_set_source_tag(task, lc_spawn_capture_async);
	g_task_set_task_data(task, job, capture_job_free);

	/* The thread has the task from here */
	thread = g_thread_try_new("lc-capture", capture_thread, task, &error);
	if (thread == NULL) {
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	g_thread_unref(thread);
}

LcSpawnOutput *
lc_spawn_capture_finish(GAsyncResult *result, GError **error)
{
	return g_task_propagate_pointer(G_TASK(result), error);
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
