/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-cron-job.c - Unit tests for LcCronJob boxed type
 */

#include "libreclaw.h"

/**
 * test_cron_job_new:
 *
 * Creates a cron job with shell_command payload kind and verifies
 * every getter returns the expected value.
 */
static void
test_cron_job_new(void)
{
    LcCronJob *job;

    job = lc_cron_job_new(
        "heartbeat",                    /* name             */
        60,                             /* interval_seconds */
        LC_CRON_PAYLOAD_SHELL_COMMAND,  /* payload_kind     */
        "echo hello",                   /* payload          */
        TRUE                            /* enabled          */
    );
    g_assert_nonnull(job);

    g_assert_cmpstr(lc_cron_job_get_name(job), ==, "heartbeat");
    g_assert_cmpuint(lc_cron_job_get_interval_seconds(job), ==, 60);
    g_assert_cmpint(lc_cron_job_get_payload_kind(job), ==,
                    LC_CRON_PAYLOAD_SHELL_COMMAND);
    g_assert_cmpstr(lc_cron_job_get_payload(job), ==, "echo hello");
    g_assert_true(lc_cron_job_get_enabled(job));

    lc_cron_job_free(job);
}

/**
 * test_cron_job_ai_prompt:
 *
 * Creates a cron job with ai_prompt payload kind and verifies the
 * kind and payload are stored correctly.
 */
static void
test_cron_job_ai_prompt(void)
{
    LcCronJob *job;

    job = lc_cron_job_new(
        "daily-summary",            /* name             */
        3600,                       /* interval_seconds */
        LC_CRON_PAYLOAD_AI_PROMPT,  /* payload_kind     */
        "Summarise today's events", /* payload          */
        FALSE                       /* enabled          */
    );
    g_assert_nonnull(job);

    g_assert_cmpstr(lc_cron_job_get_name(job), ==, "daily-summary");
    g_assert_cmpuint(lc_cron_job_get_interval_seconds(job), ==, 3600);
    g_assert_cmpint(lc_cron_job_get_payload_kind(job), ==,
                    LC_CRON_PAYLOAD_AI_PROMPT);
    g_assert_cmpstr(lc_cron_job_get_payload(job), ==,
                    "Summarise today's events");
    g_assert_false(lc_cron_job_get_enabled(job));

    lc_cron_job_free(job);
}

/**
 * test_cron_job_copy:
 *
 * Copies a cron job and verifies that the copy is an independent
 * allocation with identical field values.
 */
static void
test_cron_job_copy(void)
{
    LcCronJob *orig;
    LcCronJob *copy;

    orig = lc_cron_job_new(
        "backup", 120,
        LC_CRON_PAYLOAD_SHELL_COMMAND,
        "tar czf /tmp/backup.tar.gz /data",
        TRUE
    );
    g_assert_nonnull(orig);

    copy = lc_cron_job_copy(orig);
    g_assert_nonnull(copy);
    g_assert_true(orig != copy);

    g_assert_cmpstr(lc_cron_job_get_name(copy), ==,
                    lc_cron_job_get_name(orig));
    g_assert_cmpuint(lc_cron_job_get_interval_seconds(copy), ==,
                     lc_cron_job_get_interval_seconds(orig));
    g_assert_cmpint(lc_cron_job_get_payload_kind(copy), ==,
                    lc_cron_job_get_payload_kind(orig));
    g_assert_cmpstr(lc_cron_job_get_payload(copy), ==,
                    lc_cron_job_get_payload(orig));
    g_assert_cmpint(lc_cron_job_get_enabled(copy), ==,
                    lc_cron_job_get_enabled(orig));

    lc_cron_job_free(orig);
    lc_cron_job_free(copy);
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/cron-job/new", test_cron_job_new);
    g_test_add_func("/cron-job/ai-prompt", test_cron_job_ai_prompt);
    g_test_add_func("/cron-job/copy", test_cron_job_copy);

    return g_test_run();
}
