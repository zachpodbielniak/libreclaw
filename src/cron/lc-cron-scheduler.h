/*
 * lc-cron-scheduler.h - Periodic task scheduler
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
#include <time.h>

G_BEGIN_DECLS

#define LC_TYPE_CRON_SCHEDULER (lc_cron_scheduler_get_type())

G_DECLARE_FINAL_TYPE(LcCronScheduler, lc_cron_scheduler, LC, CRON_SCHEDULER, GObject)

/**
 * lc_cron_scheduler_new:
 *
 * Creates a new cron scheduler. The scheduler starts in a stopped
 * state; call lc_cron_scheduler_start() to begin dispatching jobs.
 *
 * Returns: (transfer full): a new #LcCronScheduler
 */
LcCronScheduler *
lc_cron_scheduler_new(void);

/**
 * lc_cron_scheduler_add_job:
 * @self: an #LcCronScheduler
 * @job: (transfer none): the #LcCronJob to add
 *
 * Registers a cron job with the scheduler. If the scheduler is
 * already running and @job is enabled, the job begins firing
 * immediately at its configured interval. The scheduler takes
 * its own copy of @job.
 */
void
lc_cron_scheduler_add_job(
    LcCronScheduler *self,
    LcCronJob       *job
);

/**
 * lc_cron_scheduler_remove_job:
 * @self: an #LcCronScheduler
 * @name: the name of the job to remove
 *
 * Removes the cron job identified by @name. If the job is currently
 * scheduled, its timer is cancelled. Does nothing if no job with
 * @name exists.
 */
void
lc_cron_scheduler_remove_job(
    LcCronScheduler *self,
    const gchar     *name
);

/**
 * lc_cron_scheduler_start:
 * @self: an #LcCronScheduler
 *
 * Starts the scheduler. All registered enabled jobs begin firing at
 * their configured intervals. Has no effect if the scheduler is
 * already running.
 */
void
lc_cron_scheduler_start(LcCronScheduler *self);

/**
 * lc_cron_scheduler_stop:
 * @self: an #LcCronScheduler
 *
 * Stops the scheduler. All active timers are cancelled. Registered
 * jobs are retained and will resume when lc_cron_scheduler_start()
 * is called again.
 */
void
lc_cron_scheduler_stop(LcCronScheduler *self);

/**
 * lc_cron_scheduler_list_jobs:
 * @self: an #LcCronScheduler
 *
 * Returns a list of all registered cron jobs.
 *
 * Returns: (transfer container) (element-type LcCronJob): a #GList
 *   of #LcCronJob. The list itself should be freed with g_list_free(),
 *   but the elements are owned by the scheduler.
 */
GList *
lc_cron_scheduler_list_jobs(LcCronScheduler *self);

/**
 * lc_cron_expression_matches:
 * @schedule: a 5-field cron expression ("MIN HOUR DOM MON DOW")
 * @when: the time to test against (local time)
 *
 * Returns %TRUE if all five fields of @schedule match @when.
 * This is a public utility suitable for any code that needs to
 * test wall-clock time against a cron expression (e.g. heartbeat).
 *
 * Returns: %TRUE if the expression matches
 */
gboolean
lc_cron_expression_matches(const gchar     *schedule,
                           const struct tm *when);

/**
 * lc_cron_expression_check:
 * @schedule: a 5-field cron expression
 * @error: (out) (optional): return location for a #GError
 *
 * Whether @schedule is one lc_cron_expression_matches() can read.
 *
 * Separate from the matcher because that runs once a minute for the
 * life of the process: a warning there is a log line a minute for as
 * long as the typo lives.  The matcher refuses silently and this says
 * why, once, when the job is added.
 *
 * A field it cannot read is an error rather than a zero.  Falling
 * through to g_ascii_strtoll() is what made `MON` select Sunday and
 * `JAN` select nothing -- a typo choosing a different working behaviour
 * that no message could describe.
 *
 * Returns: %TRUE if every field is understood
 */
gboolean
lc_cron_expression_check(const gchar *schedule, GError **error);

/**
 * lc_cron_scheduler_job_started:
 * @self: an #LcCronScheduler
 * @job_name: the name of the job that started executing
 *
 * Increments the running count for the named job. Call this from
 * the "job-triggered" signal handler when execution begins.
 */
void
lc_cron_scheduler_job_started(LcCronScheduler *self,
                              const gchar     *job_name);

/**
 * lc_cron_scheduler_job_finished:
 * @self: an #LcCronScheduler
 * @job_name: the name of the job that finished
 *
 * Decrements the running count for the named job. Call this when
 * the job execution completes (success or failure).
 */
void
lc_cron_scheduler_job_finished(LcCronScheduler *self,
                               const gchar     *job_name);

/**
 * lc_cron_scheduler_get_running_count:
 * @self: an #LcCronScheduler
 * @job_name: the name of the job
 *
 * Returns the current number of running instances of the named job.
 *
 * Returns: the running count
 */
guint
lc_cron_scheduler_get_running_count(LcCronScheduler *self,
                                    const gchar     *job_name);

/*
 * Signals:
 *
 * "job-triggered":
 *   void user_function(LcCronScheduler *scheduler,
 *                      LcCronJob       *job,
 *                      gpointer         user_data);
 *
 *   Emitted each time a cron job fires. Handlers receive the
 *   #LcCronJob that was triggered.
 */

G_END_DECLS
