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
 *   .done holds an exit code          → DONE  (exit code parsed)
 *   no code yet and kill(pid, 0) == 0 → RUNNING
 *   no code yet and kill(pid, 0) ENOENT → DEAD  (killed / rebooted)
 *
 * "No code yet" includes a .done the shell has created but not yet
 * written (Since 0.39.0: it used to read as DONE with no exit code).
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

/* ────────────────────────────────────────────────────────────── */
/* Job descriptor                                                 */
/* ────────────────────────────────────────────────────────────── */

#define LC_TYPE_SUBAGENT_JOB (lc_subagent_job_get_type())

GType lc_subagent_job_get_type(void) G_GNUC_CONST;

/**
 * lc_subagent_job_copy:
 * @job: an #LcSubagentJob
 *
 * Returns: (transfer full) (nullable): a deep copy of @job.
 *
 * Since: 0.24.0
 */
LcSubagentJob *
lc_subagent_job_copy(const LcSubagentJob *job);

/**
 * lc_subagent_job_free:
 * @job: (nullable): an #LcSubagentJob
 *
 * Frees @job.  Does nothing if @job is %NULL.
 *
 * Since: 0.24.0
 */
void
lc_subagent_job_free(LcSubagentJob *job);

/**
 * lc_subagent_job_get_id:
 *
 * Returns: (transfer none): the job id.
 *
 * Since: 0.24.0
 */
const gchar *
lc_subagent_job_get_id(const LcSubagentJob *job);

/**
 * lc_subagent_job_get_command:
 *
 * Returns: (transfer none): the shell command the worker runs.
 *
 * Since: 0.24.0
 */
const gchar *
lc_subagent_job_get_command(const LcSubagentJob *job);

/**
 * lc_subagent_job_get_label:
 *
 * Returns: (transfer none) (nullable): the human-readable label
 * supplied at dispatch, or %NULL.
 *
 * Since: 0.24.0
 */
const gchar *
lc_subagent_job_get_label(const LcSubagentJob *job);

/**
 * lc_subagent_job_get_origin_channel:
 *
 * Returns: (transfer none) (nullable): the channel id the job was
 * dispatched from, used to route the result back.  %NULL for jobs
 * dispatched without an origin (for example from the CLI).
 *
 * Since: 0.24.0
 */
const gchar *
lc_subagent_job_get_origin_channel(const LcSubagentJob *job);

/**
 * lc_subagent_job_get_origin_room:
 *
 * Returns: (transfer none) (nullable): the room id to route to.
 *
 * Since: 0.24.0
 */
const gchar *
lc_subagent_job_get_origin_room(const LcSubagentJob *job);

/**
 * lc_subagent_job_get_origin_thread:
 *
 * Returns: (transfer none) (nullable): the thread id to route to.
 *
 * Since: 0.24.0
 */
const gchar *
lc_subagent_job_get_origin_thread(const LcSubagentJob *job);

/**
 * lc_subagent_job_get_session_key:
 *
 * Returns: (transfer none) (nullable): the session key that dispatched
 * the job, for provenance.
 *
 * Since: 0.24.0
 */
const gchar *
lc_subagent_job_get_session_key(const LcSubagentJob *job);

/**
 * lc_subagent_job_get_started_at:
 *
 * Returns: dispatch time in epoch seconds.
 *
 * Since: 0.24.0
 */
gint64
lc_subagent_job_get_started_at(const LcSubagentJob *job);

/**
 * lc_subagent_job_get_status:
 *
 * Returns: the reconciled status at the time the descriptor was built.
 *
 * Since: 0.24.0
 */
LcSubagentStatus
lc_subagent_job_get_status(const LcSubagentJob *job);

/**
 * lc_subagent_job_get_exit_code:
 *
 * Returns: the worker exit code for a %LC_SUBAGENT_STATUS_DONE job,
 * or -1 when no sentinel was written.
 *
 * Since: 0.24.0
 */
gint
lc_subagent_job_get_exit_code(const LcSubagentJob *job);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcSubagentJob, lc_subagent_job_free)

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
 * lc_subagent_new_from_config:
 * @config: (nullable): an #LcConfig, or %NULL to use defaults
 *
 * Constructs a registry from the `ai.subagent` config section, applying
 * the documented defaults for anything unset: disabled, a state
 * directory under `$XDG_STATE_HOME/libreclaw/subagent`, four concurrent
 * jobs, and a one-hour job TTL.
 *
 * Both the daemon and the `libreclaw subagent` CLI use this so the two
 * cannot drift apart on where the registry lives.
 *
 * Returns: (transfer full): a new #LcSubagent.
 *
 * Since: 0.24.0
 */
LcSubagent *
lc_subagent_new_from_config(LcConfig *config);

/**
 * lc_subagent_is_enabled:
 * @self: the instance to query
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
 * lc_subagent_dispatch_full:
 * @self: an #LcSubagent
 * @command: the shell command to run inside the worker
 * @label: (nullable): a short human-readable description of the job
 * @origin_channel: (nullable): channel id to route the result back to
 * @origin_room: (nullable): room id to route the result back to
 * @origin_thread: (nullable): thread id to route the result back to
 * @session_key: (nullable): session key that requested the job
 * @error: return location for a #GError
 *
 * Like lc_subagent_dispatch(), but records routing metadata in the job
 * state file so a completion watcher can deliver the result back to
 * where it was requested from.  All metadata arguments are optional;
 * passing %NULL for every one is exactly equivalent to
 * lc_subagent_dispatch().
 *
 * As with lc_subagent_dispatch(), @command is passed to `bash -c`
 * **without quoting** — quoting is the caller's responsibility.  Never
 * pass unvalidated remote input.
 *
 * Returns: (transfer full) (nullable): the new job id, or %NULL on
 * error.
 *
 * Since: 0.24.0
 */
gchar *
lc_subagent_dispatch_full(LcSubagent   *self,
                          const gchar  *command,
                          const gchar  *label,
                          const gchar  *origin_channel,
                          const gchar  *origin_room,
                          const gchar  *origin_thread,
                          const gchar  *session_key,
                          GError      **error);

/**
 * lc_subagent_get_job:
 * @self: an #LcSubagent
 * @job_id: the id returned from dispatch
 * @error: return location for a #GError
 *
 * Builds a full descriptor for @job_id: the persisted record plus the
 * reconciled status and, for finished jobs, the exit code.
 *
 * Returns: (transfer full) (nullable): the job descriptor, or %NULL on
 * error.
 *
 * Since: 0.24.0
 */
LcSubagentJob *
lc_subagent_get_job(LcSubagent   *self,
                    const gchar  *job_id,
                    GError      **error);

/**
 * lc_subagent_list_jobs:
 * @self: an #LcSubagent
 * @error: return location for a #GError
 *
 * Like lc_subagent_list(), but returns full descriptors instead of bare
 * ids.  Jobs whose state files are unreadable are skipped rather than
 * failing the whole call.
 *
 * Returns: (transfer full) (element-type LcSubagentJob) (nullable): the
 * known jobs, or %NULL on error.
 *
 * Since: 0.24.0
 */
GPtrArray *
lc_subagent_list_jobs(LcSubagent  *self,
                      GError     **error);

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
 * Age is measured from when the job *finished*, not when it started.
 *
 * Returns: %TRUE on success.
 */
gboolean
lc_subagent_reap(LcSubagent  *self,
                 guint64      ttl_seconds,
                 guint       *out_count,
                 GError     **error);

/**
 * lc_subagent_reap_expired:
 * @self: an #LcSubagent
 * @out_count: (out): the number of jobs reaped
 * @error: return location for a #GError
 *
 * Reaps using the configured =ai.subagent.job_ttl_seconds=, applying the
 * policy that belongs to the *config* value rather than to the reap
 * primitive: a TTL of 0 means "never reap", and this call becomes a
 * no-op.
 *
 * lc_subagent_reap() keeps the opposite meaning for 0 -- reap
 * everything -- because there it is an operator asking by name.  Use
 * this function anywhere the TTL comes from config, and that one only
 * when a caller supplied the number.
 *
 * Returns: %TRUE on success.
 *
 * Since: 0.25.9
 */
gboolean
lc_subagent_reap_expired(LcSubagent  *self,
                         guint       *out_count,
                         GError     **error);

/**
 * lc_subagent_read_job_usage:
 * @self: an #LcSubagent
 * @job_id: the job id
 * @out_model: (out) (optional) (transfer full) (nullable): the model the
 *   job ran on
 * @out_input_tokens: (out): input tokens, 0 when unknown
 * @out_output_tokens: (out): output tokens, 0 when unknown
 *
 * Reads the token usage a prompt job's worker left behind.
 *
 * Returns %FALSE for anything that is not a readable, well-formed
 * sidecar -- a shell dispatch (which never writes one), a worker that
 * died before writing, a truncated file.  None of those are errors: the
 * job's *work* is unaffected, and the only consequence is that its spend
 * goes unrecorded, which is what happened to every prompt job before
 * 0.25.9.
 *
 * Returns: %TRUE when usage was read
 *
 * Since: 0.25.9
 */
gboolean
lc_subagent_read_job_usage(LcSubagent   *self,
                           const gchar  *job_id,
                           gchar       **out_model,
                           gint64       *out_input_tokens,
                           gint64       *out_output_tokens);

/**
 * lc_subagent_read_job_usage_full:
 * @self: an #LcSubagent
 * @job_id: the job id
 * @out_provider: (out) (optional) (transfer full) (nullable): the
 *   provider (backend, e.g. "claude-code") the job ran on; %NULL for a
 *   sidecar written before 0.30.0, which did not record it
 * @out_model: (out) (optional) (transfer full) (nullable): the model the
 *   job ran on
 * @out_input_tokens: (out): input tokens, 0 when unknown
 * @out_output_tokens: (out): output tokens, 0 when unknown
 *
 * lc_subagent_read_job_usage(), plus the provider, so a job's
 * `token_usage` row can say which backend it was billed on rather than
 * repeating the model there.
 *
 * Returns: %TRUE when usage was read
 *
 * Since: 0.30.0
 */
gboolean
lc_subagent_read_job_usage_full(LcSubagent   *self,
                                const gchar  *job_id,
                                gchar       **out_provider,
                                gchar       **out_model,
                                gint64       *out_input_tokens,
                                gint64       *out_output_tokens);

/**
 * lc_subagent_dup_job_asked_model:
 * @self: an #LcSubagent
 * @job_id: the job id
 *
 * The model name the job was run with, which may be an alias.  The one
 * lc_subagent_read_job_usage() reads is the model that answered.
 *
 * Returns: (transfer full) (nullable): the name, or %NULL when the
 *   sidecar is missing or older than 0.51.4
 *
 * Since: 0.51.4
 */
gchar *
lc_subagent_dup_job_asked_model(LcSubagent  *self,
                                const gchar *job_id);

/**
 * lc_subagent_reap_async:
 * @self: an #LcSubagent
 * @ttl_seconds: as for lc_subagent_reap()
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): completion callback
 * @user_data: data for @callback
 *
 * Asynchronous form of lc_subagent_reap().  The scan runs on a worker
 * thread because it walks the jobs directory while holding the
 * cross-process flock, which can block on a concurrent CLI dispatch.
 *
 * Since: 0.24.0
 */
void
lc_subagent_reap_async(LcSubagent          *self,
                       guint64              ttl_seconds,
                       GCancellable        *cancellable,
                       GAsyncReadyCallback  callback,
                       gpointer             user_data);

/**
 * lc_subagent_reap_finish:
 * @self: an #LcSubagent
 * @result: the #GAsyncResult
 * @out_count: (out) (optional): number of jobs reaped
 * @error: return location for a #GError
 *
 * Returns: %TRUE on success.
 *
 * Since: 0.24.0
 */
gboolean
lc_subagent_reap_finish(LcSubagent    *self,
                        GAsyncResult  *result,
                        guint         *out_count,
                        GError       **error);

/**
 * lc_subagent_set_job_ttl_seconds:
 * @self: an #LcSubagent
 * @ttl_seconds: TTL applied by the automatic sweep, in seconds
 *
 * Sets the TTL used by lc_subagent_start_watch()'s periodic reap and by
 * the reclaim attempt lc_subagent_dispatch() makes when
 * @max_concurrent_jobs is reached.
 *
 * Since: 0.24.0
 */
void
lc_subagent_set_job_ttl_seconds(LcSubagent *self,
                                guint64     ttl_seconds);

/**
 * lc_subagent_get_job_ttl_seconds:
 *
 * Returns: the TTL used by the automatic sweep.
 *
 * Since: 0.24.0
 */
guint64
lc_subagent_get_job_ttl_seconds(LcSubagent *self);

/**
 * lc_subagent_start_watch:
 * @self: an #LcSubagent
 * @sweep_interval_seconds: how often to sweep for finished jobs.  0
 *   selects the default of 30 seconds.
 * @error: return location for a #GError
 *
 * Begins watching the jobs directory and emits #LcSubagent::job-completed
 * once for each job that reaches a terminal state.
 *
 * A detached worker is reparented to init, so no %SIGCHLD ever reaches
 * this process and there is no completion callback to hook.  Detection
 * is therefore twofold: a #GFileMonitor on the jobs directory reacts to
 * the `.done` sentinel appearing (fast path for %LC_SUBAGENT_STATUS_DONE),
 * and a periodic sweep catches %LC_SUBAGENT_STATUS_DEAD jobs, which by
 * definition never write a sentinel.  The sweep also performs the
 * automatic reap that keeps @max_concurrent_jobs from wedging.
 *
 * Each job is announced at most once.  Requires the main loop to be
 * running.
 *
 * Returns: %TRUE if the watch was established.
 *
 * Since: 0.24.0
 */
gboolean
lc_subagent_start_watch(LcSubagent  *self,
                        guint        sweep_interval_seconds,
                        GError     **error);

/**
 * lc_subagent_stop_watch:
 * @self: an #LcSubagent
 *
 * Cancels the file monitor and sweep timer started by
 * lc_subagent_start_watch().  Safe to call when no watch is active.
 *
 * Since: 0.24.0
 */
void
lc_subagent_stop_watch(LcSubagent *self);

/**
 * lc_subagent_status_to_string: (skip)
 */
const gchar *
lc_subagent_status_to_string(LcSubagentStatus status);

/**
 * lc_subagent_get_routing_directive:
 *
 * The instruction injected into prompts while the subagent is enabled,
 * telling the model to route background work through the libreclaw MCP
 * tools rather than its own provider-side subagent feature.
 *
 * Exposed so the text has exactly one home and can be asserted on.
 *
 * Returns: (transfer none): the directive
 *
 * Since: 0.25.0
 */
const gchar *
lc_subagent_get_routing_directive(void);

/**
 * lc_subagent_augment_prompt:
 * @self: an #LcSubagent
 * @body: (nullable): the message body
 *
 * Returns @body with the routing directive appended, or %NULL when the
 * subagent is disabled -- so a caller can treat %NULL as "leave the
 * message alone" without checking enablement itself.
 *
 * The directive is appended rather than prepended because callers parse
 * the head of the body for reply context, mention prefixes and
 * $OVERRIDE directives.
 *
 * Returns: (transfer full) (nullable): a new string, or %NULL
 *
 * Since: 0.25.0
 */
gchar *
lc_subagent_augment_prompt(LcSubagent *self, const gchar *body);

/**
 * lc_subagent_build_prompt_command:
 * @prompt: the prompt text; must not be empty
 * @model: (nullable): an ai.providers alias or literal model id
 * @usage_path: (nullable): where the worker should write token usage
 * @config_path: (nullable): the config.yaml the worker should read
 * @ephemeral: run with no workspace and no agent identity
 *
 * Builds the shell command that runs @prompt as a one-shot agent,
 * shell-quoting every argument.
 *
 * The command invokes `libreclaw subagent-run`, which goes through
 * ai-glib and ai.providers exactly as a session does.  Until 0.25.9 it
 * invoked `claude -p` directly, which made prompt jobs the one execution
 * path that ignored the provider stack: no alias resolution, no tmux or
 * opencode backend, and no token accounting.
 *
 * @model is passed through *unresolved* -- the worker resolves it in its
 * own process, so the chat and REST paths cannot disagree about what an
 * alias means.
 *
 * Exposed separately from lc_subagent_dispatch_prompt() so the quoting
 * can be asserted on directly: a prompt is natural language, and the
 * difference between a mangled string and command execution is exactly
 * this function.
 *
 * Returns: (transfer full) (nullable): the command, or %NULL on bad input
 *
 * Since: 0.25.2
 */
gchar *
lc_subagent_build_prompt_command(const gchar *prompt,
                                 const gchar *model,
                                 const gchar *usage_path,
                                 const gchar *config_path,
                                 gboolean     ephemeral);

/**
 * lc_subagent_dispatch_prompt:
 * @self: an #LcSubagent
 * @prompt: the prompt to run as a background agent
 * @model: (nullable): model identifier, or %NULL for the CLI default
 * @label: (nullable): short description recorded on the job
 * @origin_channel: (nullable): channel to route the result back to
 * @origin_room: (nullable): room to route the result back to
 * @origin_thread: (nullable): thread to route the result back to
 * @session_key: (nullable): session that requested the job
 * @ephemeral: %TRUE to run in a throwaway temp directory instead of the
 *   workspace, so the job gets none of the workspace bootstrap
 * @error: return location for a #GError
 *
 * Runs @prompt as a detached one-shot agent job, quoting it so a prompt
 * containing quotes, backticks or `$(...)` is text rather than shell.
 *
 * This is NOT a lower-privilege alternative to lc_subagent_dispatch():
 * the spawned agent has tool access, so it stays behind the same
 * `subagent.dispatch` scope and permission group.
 *
 * Always uses the claude-code CLI. A detached one-shot is what `claude
 * -p` is for; the tmux and opencode providers are in-process clients and
 * do not have a detached equivalent, so @model is taken from config but
 * the provider is not.
 *
 * Returns: (transfer full) (nullable): the new job id, or %NULL on error
 *
 * Since: 0.25.2
 */
gchar *
lc_subagent_dispatch_prompt(LcSubagent   *self,
                            const gchar  *prompt,
                            const gchar  *model,
                            const gchar  *label,
                            const gchar  *origin_channel,
                            const gchar  *origin_room,
                            const gchar  *origin_thread,
                            const gchar  *session_key,
                            gboolean      ephemeral,
                            GError      **error);

/**
 * lc_subagent_set_workspace:
 * @self: an #LcSubagent
 * @workspace: (nullable): directory jobs run in, or %NULL to inherit
 *   libreclaw's own cwd
 *
 * Sets the working directory for dispatched jobs.  Set this to
 * `agent.workspace`: without it a worker inherits libreclaw's cwd --
 * under systemd that is the source tree -- so no job ever saw the
 * workspace, and none of its bootstrap (identity files, .mcp.json,
 * skills/) applied.
 *
 * Ephemeral prompt jobs ignore this and run in a fresh temp directory.
 *
 * Since: 0.25.5
 */
void
lc_subagent_set_workspace(LcSubagent *self, const gchar *workspace);

/**
 * lc_subagent_get_workspace:
 * @self: an #LcSubagent
 *
 * Returns: (transfer none) (nullable): the configured workspace
 *
 * Since: 0.25.5
 */
const gchar *
lc_subagent_get_workspace(LcSubagent *self);

G_END_DECLS
