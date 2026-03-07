/*
 * lc-cron-job.c - Boxed type for cron job definitions
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

/**
 * _LcCronJob:
 *
 * Private structure holding all fields for a single cron job
 * definition. This is a simple boxed type -- no GObject overhead.
 */
struct _LcCronJob {
    gchar             *name;
    guint              interval_seconds; /* 0 when schedule is set */
    gchar             *schedule;         /* nullable: 5-field cron expression */
    LcCronPayloadKind  payload_kind;
    gchar             *payload;
    gboolean           enabled;
    gchar             *output_channel;   /* nullable */
    gchar             *output_room;      /* nullable */
    gchar             *output_thread;    /* nullable */
    gboolean           suppress_heartbeat_ok;
    gchar             *model;            /* nullable: per-job model override */
    guint              max_concurrent;   /* 0 = unlimited */
};

G_DEFINE_BOXED_TYPE(LcCronJob, lc_cron_job,
                    lc_cron_job_copy,
                    lc_cron_job_free)

/**
 * lc_cron_job_new:
 * @name: a unique human-readable name for the job
 * @interval_seconds: how often the job fires in seconds; 0 when @schedule
 *   is set
 * @schedule: (nullable): 5-field cron expression for calendar-based firing;
 *   %NULL when @interval_seconds is set
 * @payload_kind: what kind of action the job performs
 * @payload: the shell command or AI prompt string
 * @enabled: whether the job should be scheduled immediately
 * @output_channel: (nullable): channel ID to send results to
 * @output_room: (nullable): target room within the channel
 * @output_thread: (nullable): target thread within the room
 * @suppress_heartbeat_ok: if %TRUE, responses starting with
 *   "HEARTBEAT_OK" are suppressed and not forwarded to the output
 *   channel
 * @model: (nullable): per-job AI model override
 *
 * Creates a new cron job definition. All string parameters are
 * copied internally. The output fields are optional -- when
 * @output_channel is %NULL, job results are only logged.
 *
 * Returns: (transfer full): a newly allocated #LcCronJob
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
){
    LcCronJob *job;

    g_return_val_if_fail(name != NULL, NULL);
    g_return_val_if_fail(payload != NULL, NULL);

    job = g_slice_new0(LcCronJob);
    job->name                  = g_strdup(name);
    job->interval_seconds      = interval_seconds;
    job->schedule              = g_strdup(schedule);
    job->payload_kind          = payload_kind;
    job->payload               = g_strdup(payload);
    job->enabled               = enabled;
    job->output_channel        = g_strdup(output_channel);
    job->output_room           = g_strdup(output_room);
    job->output_thread         = g_strdup(output_thread);
    job->suppress_heartbeat_ok = suppress_heartbeat_ok;
    job->model                 = g_strdup(model);

    return job;
}

/**
 * lc_cron_job_copy:
 * @job: an #LcCronJob
 *
 * Creates a deep copy of @job.
 *
 * Returns: (transfer full): a new #LcCronJob identical to @job
 */
LcCronJob *
lc_cron_job_copy(const LcCronJob *job)
{
    g_return_val_if_fail(job != NULL, NULL);

    {
        LcCronJob *copy;

        copy = lc_cron_job_new(job->name,
                               job->interval_seconds,
                               job->schedule,
                               job->payload_kind,
                               job->payload,
                               job->enabled,
                               job->output_channel,
                               job->output_room,
                               job->output_thread,
                               job->suppress_heartbeat_ok,
                               job->model);
        copy->max_concurrent = job->max_concurrent;
        return copy;
    }
}

/**
 * lc_cron_job_free:
 * @job: (nullable): an #LcCronJob, or %NULL
 *
 * Frees all memory associated with @job. Safe to call with %NULL.
 */
void
lc_cron_job_free(LcCronJob *job)
{
    if (job == NULL)
        return;

    g_free(job->name);
    g_free(job->schedule);
    g_free(job->payload);
    g_free(job->output_channel);
    g_free(job->output_room);
    g_free(job->output_thread);
    g_free(job->model);
    g_slice_free(LcCronJob, job);
}

/**
 * lc_cron_job_get_name:
 * @job: an #LcCronJob
 *
 * Returns the unique name of the cron job.
 *
 * Returns: (transfer none): the job name
 */
const gchar *
lc_cron_job_get_name(const LcCronJob *job)
{
    g_return_val_if_fail(job != NULL, NULL);
    return job->name;
}

/**
 * lc_cron_job_get_interval_seconds:
 * @job: an #LcCronJob
 *
 * Returns the interval between successive firings, or 0 for
 * schedule-mode jobs.
 *
 * Returns: the interval in seconds, or 0
 */
guint
lc_cron_job_get_interval_seconds(const LcCronJob *job)
{
    g_return_val_if_fail(job != NULL, 0);
    return job->interval_seconds;
}

/**
 * lc_cron_job_get_schedule:
 * @job: an #LcCronJob
 *
 * Returns the 5-field cron expression, or %NULL for interval-mode
 * jobs.
 *
 * Returns: (transfer none) (nullable): the cron expression
 */
const gchar *
lc_cron_job_get_schedule(const LcCronJob *job)
{
    g_return_val_if_fail(job != NULL, NULL);
    return job->schedule;
}

/**
 * lc_cron_job_get_payload_kind:
 * @job: an #LcCronJob
 *
 * Returns the kind of payload this job carries.
 *
 * Returns: the #LcCronPayloadKind
 */
LcCronPayloadKind
lc_cron_job_get_payload_kind(const LcCronJob *job)
{
    g_return_val_if_fail(job != NULL, LC_CRON_PAYLOAD_SHELL_COMMAND);
    return job->payload_kind;
}

/**
 * lc_cron_job_get_payload:
 * @job: an #LcCronJob
 *
 * Returns the payload string -- either a shell command or an AI
 * prompt depending on the payload kind.
 *
 * Returns: (transfer none): the payload string
 */
const gchar *
lc_cron_job_get_payload(const LcCronJob *job)
{
    g_return_val_if_fail(job != NULL, NULL);
    return job->payload;
}

/**
 * lc_cron_job_get_enabled:
 * @job: an #LcCronJob
 *
 * Checks whether this job is enabled for scheduling.
 *
 * Returns: %TRUE if the job is enabled
 */
gboolean
lc_cron_job_get_enabled(const LcCronJob *job)
{
    g_return_val_if_fail(job != NULL, FALSE);
    return job->enabled;
}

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
lc_cron_job_get_output_channel(const LcCronJob *job)
{
    g_return_val_if_fail(job != NULL, NULL);
    return job->output_channel;
}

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
lc_cron_job_get_output_room(const LcCronJob *job)
{
    g_return_val_if_fail(job != NULL, NULL);
    return job->output_room;
}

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
lc_cron_job_get_output_thread(const LcCronJob *job)
{
    g_return_val_if_fail(job != NULL, NULL);
    return job->output_thread;
}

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
lc_cron_job_get_suppress_heartbeat_ok(const LcCronJob *job)
{
    g_return_val_if_fail(job != NULL, FALSE);
    return job->suppress_heartbeat_ok;
}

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
lc_cron_job_get_model(const LcCronJob *job)
{
    g_return_val_if_fail(job != NULL, NULL);
    return job->model;
}

guint
lc_cron_job_get_max_concurrent(const LcCronJob *job)
{
    g_return_val_if_fail(job != NULL, 0);
    return job->max_concurrent;
}

void
lc_cron_job_set_max_concurrent(LcCronJob *job,
                               guint      max_concurrent)
{
    g_return_if_fail(job != NULL);
    job->max_concurrent = max_concurrent;
}
