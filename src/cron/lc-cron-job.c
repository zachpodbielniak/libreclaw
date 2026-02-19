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
    guint              interval_seconds;
    LcCronPayloadKind  payload_kind;
    gchar             *payload;
    gboolean           enabled;
};

G_DEFINE_BOXED_TYPE(LcCronJob, lc_cron_job,
                    lc_cron_job_copy,
                    lc_cron_job_free)

/**
 * lc_cron_job_new:
 * @name: a unique human-readable name for the job
 * @interval_seconds: how often the job fires, in seconds
 * @payload_kind: what kind of action the job performs
 * @payload: the shell command or AI prompt string
 * @enabled: whether the job should be scheduled immediately
 *
 * Creates a new cron job definition. All string parameters are
 * copied internally.
 *
 * Returns: (transfer full): a newly allocated #LcCronJob
 */
LcCronJob *
lc_cron_job_new(
    const gchar       *name,
    guint              interval_seconds,
    LcCronPayloadKind  payload_kind,
    const gchar       *payload,
    gboolean           enabled
){
    LcCronJob *job;

    g_return_val_if_fail(name != NULL, NULL);
    g_return_val_if_fail(payload != NULL, NULL);

    job = g_slice_new0(LcCronJob);
    job->name             = g_strdup(name);
    job->interval_seconds = interval_seconds;
    job->payload_kind     = payload_kind;
    job->payload          = g_strdup(payload);
    job->enabled          = enabled;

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

    return lc_cron_job_new(job->name,
                           job->interval_seconds,
                           job->payload_kind,
                           job->payload,
                           job->enabled);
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
    g_free(job->payload);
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
 * Returns the interval between successive firings.
 *
 * Returns: the interval in seconds
 */
guint
lc_cron_job_get_interval_seconds(const LcCronJob *job)
{
    g_return_val_if_fail(job != NULL, 0);
    return job->interval_seconds;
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
