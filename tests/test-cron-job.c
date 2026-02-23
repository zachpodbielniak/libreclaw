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
 * every getter returns the expected value. Output fields are NULL.
 */
static void
test_cron_job_new(void)
{
    LcCronJob *job;

    job = lc_cron_job_new(
        "heartbeat",                    /* name                  */
        60,                             /* interval_seconds      */
        NULL,                           /* schedule              */
        LC_CRON_PAYLOAD_SHELL_COMMAND,  /* payload_kind          */
        "echo hello",                   /* payload               */
        TRUE,                           /* enabled               */
        NULL,                           /* output_channel        */
        NULL,                           /* output_room           */
        NULL,                           /* output_thread         */
        FALSE,                          /* suppress_heartbeat_ok */
        NULL                            /* model                 */
    );
    g_assert_nonnull(job);

    g_assert_cmpstr(lc_cron_job_get_name(job), ==, "heartbeat");
    g_assert_cmpuint(lc_cron_job_get_interval_seconds(job), ==, 60);
    g_assert_cmpint(lc_cron_job_get_payload_kind(job), ==,
                    LC_CRON_PAYLOAD_SHELL_COMMAND);
    g_assert_cmpstr(lc_cron_job_get_payload(job), ==, "echo hello");
    g_assert_true(lc_cron_job_get_enabled(job));
    g_assert_null(lc_cron_job_get_output_channel(job));
    g_assert_null(lc_cron_job_get_output_room(job));
    g_assert_null(lc_cron_job_get_output_thread(job));
    g_assert_false(lc_cron_job_get_suppress_heartbeat_ok(job));
    g_assert_null(lc_cron_job_get_model(job));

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
        "daily-summary",            /* name                  */
        3600,                       /* interval_seconds      */
        NULL,                       /* schedule              */
        LC_CRON_PAYLOAD_AI_PROMPT,  /* payload_kind          */
        "Summarise today's events", /* payload               */
        FALSE,                      /* enabled               */
        NULL,                       /* output_channel        */
        NULL,                       /* output_room           */
        NULL,                       /* output_thread         */
        FALSE,                      /* suppress_heartbeat_ok */
        NULL                        /* model                 */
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
 * Copies a cron job with output fields set and verifies that the
 * copy is an independent allocation with identical field values.
 */
static void
test_cron_job_copy(void)
{
    LcCronJob *orig;
    LcCronJob *copy;

    orig = lc_cron_job_new(
        "backup", 120, NULL,
        LC_CRON_PAYLOAD_SHELL_COMMAND,
        "tar czf /tmp/backup.tar.gz /data",
        TRUE,
        "matrix",
        "!room:example.com",
        "thread-123",
        TRUE,                           /* suppress_heartbeat_ok */
        NULL                            /* model */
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
    g_assert_cmpstr(lc_cron_job_get_output_channel(copy), ==,
                    lc_cron_job_get_output_channel(orig));
    g_assert_cmpstr(lc_cron_job_get_output_room(copy), ==,
                    lc_cron_job_get_output_room(orig));
    g_assert_cmpstr(lc_cron_job_get_output_thread(copy), ==,
                    lc_cron_job_get_output_thread(orig));
    g_assert_cmpint(lc_cron_job_get_suppress_heartbeat_ok(copy), ==,
                    lc_cron_job_get_suppress_heartbeat_ok(orig));
    g_assert_null(lc_cron_job_get_model(copy));

    lc_cron_job_free(orig);
    lc_cron_job_free(copy);
}

/**
 * test_cron_job_output_routing:
 *
 * Creates a cron job with output routing fields set and verifies
 * all output getters return the expected values.
 */
static void
test_cron_job_output_routing(void)
{
    LcCronJob *job;

    job = lc_cron_job_new(
        "report",
        1800, NULL,
        LC_CRON_PAYLOAD_AI_PROMPT,
        "Generate daily report",
        TRUE,
        "matrix",
        "!reports:example.com",
        "thread-abc",
        FALSE,                          /* suppress_heartbeat_ok */
        NULL                            /* model */
    );
    g_assert_nonnull(job);

    g_assert_cmpstr(lc_cron_job_get_output_channel(job), ==, "matrix");
    g_assert_cmpstr(lc_cron_job_get_output_room(job), ==,
                    "!reports:example.com");
    g_assert_cmpstr(lc_cron_job_get_output_thread(job), ==, "thread-abc");

    lc_cron_job_free(job);
}

/**
 * test_cron_job_output_null:
 *
 * Creates a cron job without output routing and verifies all output
 * getters return NULL.
 */
static void
test_cron_job_output_null(void)
{
    LcCronJob *job;

    job = lc_cron_job_new(
        "silent-job",
        300, NULL,
        LC_CRON_PAYLOAD_SHELL_COMMAND,
        "echo ping",
        TRUE,
        NULL,
        NULL,
        NULL,
        FALSE,                          /* suppress_heartbeat_ok */
        NULL                            /* model */
    );
    g_assert_nonnull(job);

    g_assert_null(lc_cron_job_get_output_channel(job));
    g_assert_null(lc_cron_job_get_output_room(job));
    g_assert_null(lc_cron_job_get_output_thread(job));

    lc_cron_job_free(job);
}

/**
 * test_cron_job_model_override:
 *
 * Creates a cron job with a model override and verifies the getter
 * returns the expected value.
 */
static void
test_cron_job_model_override(void)
{
    LcCronJob *job;

    job = lc_cron_job_new(
        "cheap-task",
        300, NULL,
        LC_CRON_PAYLOAD_AI_PROMPT,
        "Quick check",
        TRUE,
        NULL, NULL, NULL,
        FALSE,
        "haiku"                         /* model override */
    );
    g_assert_nonnull(job);

    g_assert_cmpstr(lc_cron_job_get_model(job), ==, "haiku");

    lc_cron_job_free(job);
}

/**
 * test_cron_job_model_null:
 *
 * Creates a cron job without a model override and verifies the
 * getter returns NULL (uses global model).
 */
static void
test_cron_job_model_null(void)
{
    LcCronJob *job;

    job = lc_cron_job_new(
        "default-model",
        600, NULL,
        LC_CRON_PAYLOAD_AI_PROMPT,
        "Standard task",
        TRUE,
        NULL, NULL, NULL,
        FALSE,
        NULL                            /* no model override */
    );
    g_assert_nonnull(job);

    g_assert_null(lc_cron_job_get_model(job));

    lc_cron_job_free(job);
}

/**
 * test_cron_job_copy_with_model:
 *
 * Copies a cron job that has a model override and verifies the
 * copy preserves the model field.
 */
static void
test_cron_job_copy_with_model(void)
{
    LcCronJob *orig;
    LcCronJob *copy;

    orig = lc_cron_job_new(
        "model-test", 120, NULL,
        LC_CRON_PAYLOAD_AI_PROMPT,
        "test prompt",
        TRUE,
        "matrix", "!room:ex.com", NULL,
        FALSE,
        "sonnet"
    );
    g_assert_nonnull(orig);

    copy = lc_cron_job_copy(orig);
    g_assert_nonnull(copy);
    g_assert_true(orig != copy);

    g_assert_cmpstr(lc_cron_job_get_model(copy), ==, "sonnet");
    g_assert_cmpstr(lc_cron_job_get_model(copy), ==,
                    lc_cron_job_get_model(orig));

    lc_cron_job_free(orig);
    lc_cron_job_free(copy);
}

/**
 * test_cron_job_schedule:
 *
 * Creates a schedule-mode cron job using a 5-field cron expression and
 * verifies that the schedule getter returns the expression while
 * interval_seconds returns 0.
 */
static void
test_cron_job_schedule(void)
{
    LcCronJob *job;
    LcCronJob *copy;

    job = lc_cron_job_new(
        "morning-brief",                /* name                  */
        0,                              /* interval_seconds (0)  */
        "0 9 * * 1-5",                  /* schedule: 9am weekdays */
        LC_CRON_PAYLOAD_AI_PROMPT,      /* payload_kind          */
        "Good morning, what's on today?",
        TRUE,                           /* enabled               */
        "matrix",                       /* output_channel        */
        "!room:example.com",            /* output_room           */
        NULL,                           /* output_thread         */
        FALSE,                          /* suppress_heartbeat_ok */
        NULL                            /* model                 */
    );
    g_assert_nonnull(job);

    g_assert_cmpstr(lc_cron_job_get_name(job), ==, "morning-brief");
    g_assert_cmpuint(lc_cron_job_get_interval_seconds(job), ==, 0);
    g_assert_cmpstr(lc_cron_job_get_schedule(job), ==, "0 9 * * 1-5");
    g_assert_cmpint(lc_cron_job_get_payload_kind(job), ==,
                    LC_CRON_PAYLOAD_AI_PROMPT);
    g_assert_true(lc_cron_job_get_enabled(job));
    g_assert_null(lc_cron_job_get_model(job));

    /* Verify copy preserves schedule */
    copy = lc_cron_job_copy(job);
    g_assert_nonnull(copy);
    g_assert_cmpstr(lc_cron_job_get_schedule(copy), ==, "0 9 * * 1-5");
    g_assert_cmpuint(lc_cron_job_get_interval_seconds(copy), ==, 0);
    g_assert_true(copy != job);

    lc_cron_job_free(job);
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
    g_test_add_func("/cron-job/output-routing", test_cron_job_output_routing);
    g_test_add_func("/cron-job/output-null", test_cron_job_output_null);
    g_test_add_func("/cron-job/model-override", test_cron_job_model_override);
    g_test_add_func("/cron-job/model-null", test_cron_job_model_null);
    g_test_add_func("/cron-job/copy-with-model",
                    test_cron_job_copy_with_model);
    g_test_add_func("/cron-job/schedule",
                    test_cron_job_schedule);

    return g_test_run();
}
