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
 * @interval_seconds: how often the job fires, in seconds
 * @payload_kind: what kind of action the job performs
 * @payload: the shell command or AI prompt string
 * @enabled: whether the job should be scheduled immediately
 *
 * Creates a new cron job definition. The @payload is interpreted
 * according to @payload_kind: for %LC_CRON_PAYLOAD_SHELL_COMMAND it
 * is executed as a shell command, for %LC_CRON_PAYLOAD_AI_PROMPT it
 * is sent through an AI session.
 *
 * Returns: (transfer full): a new #LcCronJob
 */
LcCronJob *
lc_cron_job_new(
    const gchar       *name,
    guint              interval_seconds,
    LcCronPayloadKind  payload_kind,
    const gchar       *payload,
    gboolean           enabled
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
 * Returns the interval between successive firings.
 *
 * Returns: the interval in seconds
 */
guint
lc_cron_job_get_interval_seconds(const LcCronJob *job);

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

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcCronJob, lc_cron_job_free)

G_END_DECLS
