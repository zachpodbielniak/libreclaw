/*
 * lc-cron-job.h - Boxed type for cron job definitions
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

/* LcCronPayloadKind is provided via the libreclaw.h umbrella
 * through lc-enums.h */

G_BEGIN_DECLS

#define LC_TYPE_CRON_JOB (lc_cron_job_get_type())

GType lc_cron_job_get_type(void) G_GNUC_CONST;

/**
 * lc_cron_job_new:
 * @name: a unique human-readable name for the job
 * @interval_seconds: how often the job fires in seconds (interval mode);
 *   pass 0 when @schedule is set
 * @schedule: (nullable): a standard 5-field cron expression
 *   ("MIN HOUR DOM MON DOW") for calendar-based scheduling; pass %NULL
 *   when @interval_seconds is set.  Exactly one of @interval_seconds or
 *   @schedule must be non-zero / non-%NULL.
 * @payload_kind: what kind of action the job performs
 * @payload: the shell command or AI prompt string
 * @enabled: whether the job should be scheduled immediately
 * @output_channel: (nullable): channel ID to send results to
 * @output_room: (nullable): target room within the channel
 * @output_thread: (nullable): target thread within the room
 * @suppress_heartbeat_ok: if %TRUE, responses starting with
 *   "HEARTBEAT_OK" are suppressed and not forwarded to the output
 *   channel
 * @model: (nullable): AI model override for this job, or %NULL
 *   to use the global model
 *
 * Creates a new cron job definition. The @payload is interpreted
 * according to @payload_kind: for %LC_CRON_PAYLOAD_SHELL_COMMAND it
 * is executed as a shell command, for %LC_CRON_PAYLOAD_AI_PROMPT it
 * is sent through an AI session.
 *
 * When @schedule is set the scheduler fires the job by checking all
 * registered schedule-mode jobs once per minute at the top of each
 * minute, using standard cron field matching (* / ranges / lists / steps).
 *
 * If @output_channel is non-%NULL, job results are sent to that
 * channel after execution. If %NULL, results are only logged.
 *
 * Returns: (transfer full): a new #LcCronJob
 */
LcCronJob *
lc_cron_job_new(
    const gchar       *name,
    guint              interval_seconds,
    const gchar       *schedule,
    LcCronPayloadKind  payload_kind,
    const gchar       *payload,
    gboolean           enabled,
    const gchar       *output_channel,
    const gchar       *output_room,
    const gchar       *output_thread,
    gboolean           suppress_heartbeat_ok,
    const gchar       *model
);

/**
 * lc_cron_job_copy:
 * @job: an #LcCronJob
 *
 * Creates a deep copy of @job.
 *
 * Returns: (transfer full): a copy of @job
 */
LcCronJob *
lc_cron_job_copy(const LcCronJob *job);

/**
 * lc_cron_job_free:
 * @job: (nullable): an #LcCronJob, or %NULL
 *
 * Frees the memory associated with @job. If @job is %NULL, this
 * function does nothing.
 */
void
lc_cron_job_free(LcCronJob *job);

/**
 * lc_cron_job_get_name:
 * @job: an #LcCronJob
 *
 * Returns the unique name of the cron job.
 *
 * Returns: (transfer none): the job name
 */
const gchar *
lc_cron_job_get_name(const LcCronJob *job);

/**
 * lc_cron_job_get_interval_seconds:
 * @job: an #LcCronJob
 *
 * Returns the interval between successive firings, or 0 if the job
 * uses a cron @schedule expression instead.
 *
 * Returns: the interval in seconds, or 0 for schedule-mode jobs
 */
guint
lc_cron_job_get_interval_seconds(const LcCronJob *job);

/**
 * lc_cron_job_get_schedule:
 * @job: an #LcCronJob
 *
 * Returns the 5-field cron expression used for calendar-based
 * scheduling (e.g. "0 9 * * 1-5" for 9am on weekdays), or %NULL
 * if the job uses a fixed @interval_seconds instead.
 *
 * Returns: (transfer none) (nullable): the cron expression, or %NULL
 */
const gchar *
lc_cron_job_get_schedule(const LcCronJob *job);

/**
 * lc_cron_job_get_payload_kind:
 * @job: an #LcCronJob
 *
 * Returns the kind of payload this job carries.
 *
 * Returns: the #LcCronPayloadKind
 */
LcCronPayloadKind
lc_cron_job_get_payload_kind(const LcCronJob *job);

/**
 * lc_cron_job_get_payload:
 * @job: an #LcCronJob
 *
 * Returns the payload string -- either a shell command or an AI prompt
 * depending on the payload kind.
 *
 * Returns: (transfer none): the payload string
 */
const gchar *
lc_cron_job_get_payload(const LcCronJob *job);

/**
 * lc_cron_job_get_enabled:
 * @job: an #LcCronJob
 *
 * Checks whether this job is enabled for scheduling.
 *
 * Returns: %TRUE if the job is enabled
 */
gboolean
lc_cron_job_get_enabled(const LcCronJob *job);

/**
 * lc_cron_job_get_output_channel:
 * @job: an #LcCronJob
 *
 * Returns the channel ID that this job's results should be sent to,
 * or %NULL if results should only be logged.
 *
 * Returns: (transfer none) (nullable): the output channel ID
 */
const gchar *
lc_cron_job_get_output_channel(const LcCronJob *job);

/**
 * lc_cron_job_get_output_room:
 * @job: an #LcCronJob
 *
 * Returns the target room ID within the output channel, or %NULL
 * if no specific room is targeted.
 *
 * Returns: (transfer none) (nullable): the output room ID
 */
const gchar *
lc_cron_job_get_output_room(const LcCronJob *job);

/**
 * lc_cron_job_get_output_thread:
 * @job: an #LcCronJob
 *
 * Returns the target thread ID within the output room, or %NULL
 * if no specific thread is targeted.
 *
 * Returns: (transfer none) (nullable): the output thread ID
 */
const gchar *
lc_cron_job_get_output_thread(const LcCronJob *job);

/**
 * lc_cron_job_get_suppress_heartbeat_ok:
 * @job: an #LcCronJob
 *
 * Checks whether this job should suppress responses that start with
 * "HEARTBEAT_OK". When enabled, such responses are logged but not
 * forwarded to the output channel.
 *
 * Returns: %TRUE if HEARTBEAT_OK suppression is enabled
 */
gboolean
lc_cron_job_get_suppress_heartbeat_ok(const LcCronJob *job);

/**
 * lc_cron_job_get_model:
 * @job: an #LcCronJob
 *
 * Returns the per-job model override, or %NULL if the job should
 * use the global model configured in the AI section.
 *
 * Returns: (transfer none) (nullable): the model identifier
 */
const gchar *
lc_cron_job_get_model(const LcCronJob *job);

/**
 * lc_cron_job_get_max_concurrent:
 * @job: an #LcCronJob
 *
 * Returns the maximum number of concurrent executions allowed for
 * this job. When the limit is reached, further triggers are skipped
 * until a running instance finishes. A value of 0 means unlimited.
 *
 * Returns: the max concurrent count (0 = unlimited)
 */
guint
lc_cron_job_get_max_concurrent(const LcCronJob *job);

/**
 * lc_cron_job_set_max_concurrent:
 * @job: an #LcCronJob
 * @max_concurrent: maximum concurrent executions (0 = unlimited)
 *
 * Sets the overlap prevention limit for this job.
 */
void
lc_cron_job_set_max_concurrent(LcCronJob *job,
                               guint      max_concurrent);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcCronJob, lc_cron_job_free)

G_END_DECLS
