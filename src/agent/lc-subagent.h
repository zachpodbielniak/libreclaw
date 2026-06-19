/*
 * lc-subagent.h - Persistent-worker subagent registry for LibreClaw.
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Overview
 * ========
 * LibreClaw spawns one ephemeral pane per inbound message and reaps
 * it when the reply is delivered.  Any subagent spawned inside that
 * pane therefore dies with it — useless for long-running work.
 *
 * LcSubagent decouples worker lifetime from reply lifetime by spawning
 * each job as a session-detached child (setsid) whose state is written
 * to a per-job state file on disk.  Because the worker is detached it
 * survives the death of the dispatching pane *and* of the LibreClaw
 * process itself; the next reply-cycle reads the state directory back
 * and finds the job still alive (or now finished).
 *
 * On dispatch the registry writes:
 *
 *   <state_dir>/jobs/<id>.json   — registry record (pid, cmd, times)
 *   <state_dir>/jobs/<id>.out    — captured stdout+stderr (worker writes)
 *   <state_dir>/jobs/<id>.done   — sentinel containing the exit code
 *                                  (worker writes only on clean exit)
 *
 * Status reconciliation
 * =====================
 *   .done file exists                 → DONE  (exit code parsed)
 *   no .done and kill(pid, 0) == 0    → RUNNING
 *   no .done and kill(pid, 0) ENOENT  → DEAD  (killed / rebooted)
 *
 * The .done sentinel is sticky: a DONE job stays DONE even after a
 * host reboot recycles the pid.
 *
 * Opt-in
 * ======
 * Construction requires the explicit @enabled flag (mirroring
 * ai.subagent.enabled in config.yaml).  When disabled, every public
 * mutator returns LC_SUBAGENT_ERROR_DISABLED and touches nothing on
 * disk.
 *
 * Concurrency
 * ===========
 * dispatch/reap take an advisory flock on <state_dir>/.lock so that
 * concurrent invocations from two libreclaw processes (or the agent
 * pane plus a CLI invocation) cannot race the registry.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>
#include <gio/gio.h>

G_BEGIN_DECLS

#define LC_TYPE_SUBAGENT (lc_subagent_get_type())
G_DECLARE_FINAL_TYPE(LcSubagent, lc_subagent, LC, SUBAGENT, GObject)

/**
 * LcSubagentError:
 * @LC_SUBAGENT_ERROR_DISABLED: feature is not enabled in config.yaml
 * @LC_SUBAGENT_ERROR_INVALID_ARG: caller passed a NULL / empty required arg
 * @LC_SUBAGENT_ERROR_LIMIT: max_concurrent_jobs would be exceeded
 * @LC_SUBAGENT_ERROR_NOT_FOUND: job_id is unknown to the registry
 * @LC_SUBAGENT_ERROR_SPAWN: failed to spawn the worker process
 * @LC_SUBAGENT_ERROR_STATE: a state file is corrupt or unreadable
 * @LC_SUBAGENT_ERROR_IO: filesystem error (mkdir, write, etc.)
 */
typedef enum {
    LC_SUBAGENT_ERROR_DISABLED,
    LC_SUBAGENT_ERROR_INVALID_ARG,
    LC_SUBAGENT_ERROR_LIMIT,
    LC_SUBAGENT_ERROR_NOT_FOUND,
    LC_SUBAGENT_ERROR_SPAWN,
    LC_SUBAGENT_ERROR_STATE,
    LC_SUBAGENT_ERROR_IO
} LcSubagentError;

#define LC_SUBAGENT_ERROR (lc_subagent_error_quark())
GQuark lc_subagent_error_quark(void);

/**
 * LcSubagentStatus:
 *
 * Live status of a dispatched job.  RUNNING is only reported when the
 * worker pid is observed alive AND the .done sentinel is absent.
 * DONE is sticky once observed.  DEAD means the pid is gone but no
 * .done sentinel was written — the worker was killed or the host
 * rebooted.
 */
typedef enum {
    LC_SUBAGENT_STATUS_RUNNING = 0,
    LC_SUBAGENT_STATUS_DONE,
    LC_SUBAGENT_STATUS_DEAD
} LcSubagentStatus;

/**
 * lc_subagent_new:
 * @enabled: whether ai.subagent.enabled is true
 * @state_dir: absolute path to the per-user state directory
 * @max_concurrent_jobs: ceiling enforced on dispatch (0 = unlimited)
 *
 * Constructs a registry handle.  Does not touch the filesystem until a
 * mutating call is made (dispatch / reap).
 *
 * Returns: (transfer full): a new #LcSubagent.
 */
LcSubagent *
lc_subagent_new(gboolean      enabled,
                const gchar  *state_dir,
                guint         max_concurrent_jobs);

/**
 * lc_subagent_is_enabled:
 *
 * Returns: whether the opt-in gate is on for this handle.
 */
gboolean
lc_subagent_is_enabled(LcSubagent *self);

/**
 * lc_subagent_get_state_dir:
 *
 * Returns: (transfer none): the state directory path passed at
 * construction time.
 */
const gchar *
lc_subagent_get_state_dir(LcSubagent *self);

/**
 * lc_subagent_dispatch:
 * @self: an #LcSubagent
 * @command: the shell command to run inside the worker
 * @error: return location for a #GError
 *
 * Spawns @command as a detached child, registers state, and returns
 * the job id.  Returns immediately — does not wait for the worker to
 * complete.
 *
 * Returns: (transfer full) (nullable): the new job id, or NULL on
 * error.
 */
gchar *
lc_subagent_dispatch(LcSubagent   *self,
                     const gchar  *command,
                     GError      **error);

/**
 * lc_subagent_status:
 * @self: an #LcSubagent
 * @job_id: the id returned from dispatch
 * @out_status: (out): populated on success
 * @error: return location for a #GError
 *
 * Reconciles state file vs pid vs sentinel and populates @out_status.
 *
 * Returns: %TRUE on success.
 */
gboolean
lc_subagent_status(LcSubagent        *self,
                   const gchar       *job_id,
                   LcSubagentStatus  *out_status,
                   GError           **error);

/**
 * lc_subagent_result:
 * @self: an #LcSubagent
 * @job_id: the id returned from dispatch
 * @error: return location for a #GError
 *
 * Returns the captured stdout+stderr bytes of the job.  Calling this
 * on a RUNNING job returns the bytes captured so far.
 *
 * Returns: (transfer full) (nullable): captured output, or NULL on
 * error.
 */
gchar *
lc_subagent_result(LcSubagent   *self,
                   const gchar  *job_id,
                   GError      **error);

/**
 * lc_subagent_exit_code:
 * @self: an #LcSubagent
 * @job_id: the id returned from dispatch
 * @out_exit_code: (out): populated on success
 * @error: return location for a #GError
 *
 * Reads the exit code from the .done sentinel.  Fails with
 * %LC_SUBAGENT_ERROR_STATE if the job has not finished cleanly (status
 * is not DONE).
 *
 * Returns: %TRUE on success.
 */
gboolean
lc_subagent_exit_code(LcSubagent  *self,
                      const gchar *job_id,
                      gint        *out_exit_code,
                      GError     **error);

/**
 * lc_subagent_list:
 * @self: an #LcSubagent
 * @error: return location for a #GError
 *
 * Returns the ids of every job known to the registry, in arbitrary
 * order.  Includes RUNNING, DONE, and DEAD jobs until they are reaped.
 *
 * Returns: (transfer full) (element-type utf8): list of job ids, or
 * NULL on error.  An empty registry returns an empty (non-NULL)
 * #GPtrArray.
 */
GPtrArray *
lc_subagent_list(LcSubagent  *self,
                 GError     **error);

/**
 * lc_subagent_reap:
 * @self: an #LcSubagent
 * @ttl_seconds: terminal-state jobs older than this are deleted.
 *   0 means "reap every terminal job regardless of age".
 * @out_count: (out): the number of jobs reaped.
 * @error: return location for a #GError
 *
 * Removes terminal-state (DONE / DEAD) state and output files older
 * than @ttl_seconds.  RUNNING jobs are left untouched.
 *
 * Returns: %TRUE on success.
 */
gboolean
lc_subagent_reap(LcSubagent  *self,
                 guint64      ttl_seconds,
                 guint       *out_count,
                 GError     **error);

/**
 * lc_subagent_status_to_string: (skip)
 */
const gchar *
lc_subagent_status_to_string(LcSubagentStatus status);

G_END_DECLS
