/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-cron-scheduler.c - Unit tests for LcCronScheduler
 *
 * Tests scheduler construction, job registration, removal, listing,
 * and start/stop lifecycle. Timer-based triggering is not tested
 * directly since it requires a running GMainLoop.
 */

#include "libreclaw.h"

/**
 * test_cron_scheduler_new:
 *
 * Verifies that a new scheduler is created in a clean state with
 * no registered jobs.
 */
static void
test_cron_scheduler_new(void)
{
    g_autoptr(LcCronScheduler) sched = NULL;
    GList *jobs;

    sched = lc_cron_scheduler_new();
    g_assert_nonnull(sched);

    jobs = lc_cron_scheduler_list_jobs(sched);
    g_assert_null(jobs);
}

/**
 * test_cron_scheduler_add_job:
 *
 * Adds a job and verifies it appears in the job list.
 */
static void
test_cron_scheduler_add_job(void)
{
    g_autoptr(LcCronScheduler) sched = NULL;
    g_autoptr(LcCronJob) job = NULL;
    GList *jobs;
    LcCronJob *found;

    sched = lc_cron_scheduler_new();

    job = lc_cron_job_new(
        "heartbeat", 60, NULL,
        LC_CRON_PAYLOAD_SHELL_COMMAND,
        "echo heartbeat",
        TRUE, NULL, NULL, NULL, FALSE, NULL
    );

    lc_cron_scheduler_add_job(sched, job);

    jobs = lc_cron_scheduler_list_jobs(sched);
    g_assert_nonnull(jobs);
    g_assert_cmpuint(g_list_length(jobs), ==, 1);

    found = (LcCronJob *)jobs->data;
    g_assert_cmpstr(lc_cron_job_get_name(found), ==, "heartbeat");

    g_list_free(jobs);
}

/**
 * test_cron_scheduler_remove_job:
 *
 * Adds a job, then removes it, and verifies the list is empty.
 */
static void
test_cron_scheduler_remove_job(void)
{
    g_autoptr(LcCronScheduler) sched = NULL;
    g_autoptr(LcCronJob) job = NULL;
    GList *jobs;

    sched = lc_cron_scheduler_new();

    job = lc_cron_job_new(
        "cleanup", 120, NULL,
        LC_CRON_PAYLOAD_SHELL_COMMAND,
        "rm -f /tmp/stale",
        TRUE, NULL, NULL, NULL, FALSE, NULL
    );

    lc_cron_scheduler_add_job(sched, job);

    /* Verify it was added */
    jobs = lc_cron_scheduler_list_jobs(sched);
    g_assert_cmpuint(g_list_length(jobs), ==, 1);
    g_list_free(jobs);

    /* Remove and verify */
    lc_cron_scheduler_remove_job(sched, "cleanup");

    jobs = lc_cron_scheduler_list_jobs(sched);
    g_assert_null(jobs);
}

/**
 * test_cron_scheduler_start_stop:
 *
 * Verifies that start/stop can be called without crashing and that
 * double-start or double-stop is harmless.
 */
static void
test_cron_scheduler_start_stop(void)
{
    g_autoptr(LcCronScheduler) sched = NULL;
    g_autoptr(LcCronJob) job = NULL;

    sched = lc_cron_scheduler_new();

    job = lc_cron_job_new(
        "test-timer", 300, NULL,
        LC_CRON_PAYLOAD_AI_PROMPT,
        "check status",
        TRUE, NULL, NULL, NULL, FALSE, NULL
    );

    lc_cron_scheduler_add_job(sched, job);

    /* Start should not crash */
    lc_cron_scheduler_start(sched);

    /* Double start should be harmless */
    lc_cron_scheduler_start(sched);

    /* Stop should not crash */
    lc_cron_scheduler_stop(sched);

    /* Double stop should be harmless */
    lc_cron_scheduler_stop(sched);
}

/**
 * test_cron_scheduler_multiple_jobs:
 *
 * Adds multiple jobs and verifies they all appear in the list.
 */
static void
test_cron_scheduler_multiple_jobs(void)
{
    g_autoptr(LcCronScheduler) sched = NULL;
    g_autoptr(LcCronJob) job1 = NULL;
    g_autoptr(LcCronJob) job2 = NULL;
    g_autoptr(LcCronJob) job3 = NULL;
    GList *jobs;

    sched = lc_cron_scheduler_new();

    job1 = lc_cron_job_new("alpha", 60, NULL, LC_CRON_PAYLOAD_SHELL_COMMAND,
                           "echo alpha", TRUE, NULL, NULL, NULL, FALSE, NULL);
    job2 = lc_cron_job_new("beta", 120, NULL, LC_CRON_PAYLOAD_AI_PROMPT,
                           "check beta", FALSE, NULL, NULL, NULL, FALSE, NULL);
    job3 = lc_cron_job_new("gamma", 300, NULL, LC_CRON_PAYLOAD_SHELL_COMMAND,
                           "echo gamma", TRUE, NULL, NULL, NULL, FALSE, NULL);

    lc_cron_scheduler_add_job(sched, job1);
    lc_cron_scheduler_add_job(sched, job2);
    lc_cron_scheduler_add_job(sched, job3);

    jobs = lc_cron_scheduler_list_jobs(sched);
    g_assert_cmpuint(g_list_length(jobs), ==, 3);

    g_list_free(jobs);
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/cron-scheduler/new",
                    test_cron_scheduler_new);
    g_test_add_func("/cron-scheduler/add-job",
                    test_cron_scheduler_add_job);
    g_test_add_func("/cron-scheduler/remove-job",
                    test_cron_scheduler_remove_job);
    g_test_add_func("/cron-scheduler/start-stop",
                    test_cron_scheduler_start_stop);
    g_test_add_func("/cron-scheduler/multiple-jobs",
                    test_cron_scheduler_multiple_jobs);

    return g_test_run();
}
