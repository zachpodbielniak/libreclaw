/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * lc-spawn.h - Start a child process without forking on the main loop.
 *
 * g_subprocess_new() and g_subprocess_launcher_spawnv() fork and exec
 * before they return -- and on the fork+exec path (a child setup, a
 * large process, an exec that has to page a binary in) the parent waits
 * for the exec to report.  Called from a main-loop callback, that wait
 * is every channel's, every timer's and the API's (VENTURE #596: a
 * config `commands:` shell_command did exactly that).  These start the
 * child on a worker and hand it back to the caller's context, then go on
 * as the caller would have: g_subprocess_communicate_utf8_async() with
 * the caller's own callback, so its *_finish(G_SUBPROCESS(source), ...)
 * is unchanged.
 *
 * Private to liblc: not installed, not in the GIR.
 */

#pragma once

#include <gio/gio.h>

G_BEGIN_DECLS

/*
 * LcSpawnFailedFunc:
 * @error: why the child could not be started
 * @user_data: the caller's data, given back once
 *
 * Called on the caller's context instead of the communicate callback
 * when the spawn itself failed.  It owns @user_data from then on.
 */
typedef void (*LcSpawnFailedFunc)(const GError *error,
                                  gpointer      user_data);

/*
 * lc_spawn_communicate_utf8_async:
 * @launcher: (nullable): what to spawn with (cwd, environment, flags);
 *   referenced, and not changed afterwards except to take @stdin_buf's
 *   descriptor.  %NULL: a launcher with
 *   @flags.
 * @flags: used only when @launcher is %NULL
 * @argv: the command (copied)
 * @stdin_buf: (nullable): the child's stdin (copied).  Written to a
 *   sealed memfd on the worker and given to the child as a file, never
 *   piped: a child that exits without reading it must not cost the
 *   caller its stdout (VENTURE #882).  The launcher is then given that
 *   descriptor, so it must not have %G_SUBPROCESS_FLAGS_STDIN_PIPE or
 *   %G_SUBPROCESS_FLAGS_STDIN_INHERIT and must not be reused.
 * @callback: g_subprocess_communicate_utf8_async()'s callback; its
 *   source object is the #GSubprocess
 * @failed: called instead when nothing started
 * @user_data: for exactly one of @callback and @failed
 *
 * Spawns on a worker thread, then communicates from the thread-default
 * context that was current when this was called.
 */
G_GNUC_INTERNAL
void lc_spawn_communicate_utf8_async(GSubprocessLauncher *launcher,
                                     GSubprocessFlags     flags,
                                     const gchar * const *argv,
                                     const gchar         *stdin_buf,
                                     GAsyncReadyCallback  callback,
                                     LcSpawnFailedFunc    failed,
                                     gpointer             user_data);

/* What a child wrote, and how it ended: lc_spawn_capture_async(). */
typedef struct {
	gchar    *text;        /* stdout and stderr, valid UTF-8 */
	gboolean  cut;         /* there was more */
	gboolean  successful;  /* it exited with 0 */
} LcSpawnOutput;

G_GNUC_INTERNAL
void lc_spawn_output_free(LcSpawnOutput *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcSpawnOutput, lc_spawn_output_free)

/*
 * lc_spawn_capture_async:
 * @what: for the log, whose child it is
 * @argv: the command (copied)
 * @max_bytes: the most of its output that is read and kept
 *
 * Runs a child to its end and keeps the start of what it writes, stdout and
 * stderr in one (VENTURE #1178).  For a child nobody stands behind, which
 * may write without end: lc_spawn_communicate_utf8_async() reads all of it,
 * on the loop.
 *
 * Nothing after @max_bytes is read.  It is thrown away inside the kernel,
 * pipe to /dev/null, and the child goes on to its end: closing the pipe
 * would kill a backup in the middle for talking much, and its exit status
 * would be that.  One that never ends is waited for, in little memory, and
 * the log says so once.
 *
 * All of it is on a thread of the child's own, not one of GTask's few: a
 * child may take hours.  @callback is called on the thread-default context
 * of now, without a source object.
 */
G_GNUC_INTERNAL
void lc_spawn_capture_async(const gchar         *what,
                            const gchar * const *argv,
                            gsize                max_bytes,
                            GAsyncReadyCallback  callback,
                            gpointer             user_data);

/*
 * lc_spawn_capture_finish:
 *
 * Returns: (transfer full) (nullable): the output, or %NULL with @error set
 *   when the child was not started or its output not read
 */
G_GNUC_INTERNAL
LcSpawnOutput *lc_spawn_capture_finish(GAsyncResult  *result,
                                       GError       **error);

/*
 * lc_spawn_source_launcher_new:
 * @source_root: libreclaw's own checkout
 *
 * For !check-upgrade and !upgrade: git and make in @source_root, stdout and
 * stderr in one pipe.  A host may have set GIT_DIR and the like for the
 * agent's CLIs, which inherit them; here they would name another repository
 * than the one this is about, so they are left out.
 *
 * Returns: (transfer full): the launcher
 */
G_GNUC_INTERNAL
GSubprocessLauncher *lc_spawn_source_launcher_new(const gchar *source_root);

/*
 * lc_spawn_test_set_stall_ms:
 * @ms: how long every spawn waits before it starts the child, 0 for not
 *
 * Test seam: makes the spawn step slow, wherever it runs, so a test can
 * show it does not run on the loop.
 */
G_GNUC_INTERNAL
void lc_spawn_test_set_stall_ms(guint ms);

G_END_DECLS
