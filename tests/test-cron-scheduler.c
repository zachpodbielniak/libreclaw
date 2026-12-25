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
#include "cron/lc-cron-scheduler-private.h"

#include <string.h>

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

    /* Remove and verify.  By the job's own name string, as a config reload
     * does: the log line used to read it after the job was freed. */
    jobs = lc_cron_scheduler_list_jobs(sched);
    g_test_expect_message("LibreClaw", G_LOG_LEVEL_INFO,
                          "Cron job removed: 'cleanup'");
    lc_cron_scheduler_remove_job(sched, lc_cron_job_get_name(jobs->data));
    g_test_assert_expected_messages();
    g_list_free(jobs);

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

/* ── The expression matcher ──────────────────────────────────────── */

/*
 * lc_cron_expression_matches() had no test at all, which is how three
 * divergences from the "standard 5-field cron" the docs promise
 * survived.  These are written against the behaviour Vixie cron and
 * POSIX specify, not against what the code did.
 */

/* A local-time struct tm for a given wall clock. */
static struct tm
at(gint year, gint month, gint day, gint hour, gint minute)
{
    struct tm when;
    time_t stamp;

    memset(&when, 0, sizeof when);
    when.tm_year = year - 1900;
    when.tm_mon  = month - 1;
    when.tm_mday = day;
    when.tm_hour = hour;
    when.tm_min  = minute;
    when.tm_isdst = -1;

    /* Through mktime so tm_wday is filled in for us. */
    stamp = mktime(&when);
    localtime_r(&stamp, &when);

    return when;
}

/*
 * Cron's oldest oddity: when BOTH day fields are restricted the match is
 * day-of-month OR day-of-week, not AND.
 *
 * `0 0 13 * 5` is the thirteenth *and* every Friday, which is where the
 * "Friday the 13th" cron folklore comes from.  This matched with &&, so
 * it fired only on a Friday that was also the 13th -- once or twice a
 * year instead of roughly sixty times.
 */
static void
test_both_day_fields_restricted_is_an_or(void)
{
    struct tm friday_the_13th = at(2026, 3, 13, 0, 0);
    struct tm the_13th        = at(2026, 1, 13, 0, 0);
    struct tm a_friday        = at(2026, 1, 2, 0, 0);
    struct tm neither         = at(2026, 1, 5, 0, 0);

    g_assert_true(lc_cron_expression_matches("0 0 13 * 5", &friday_the_13th));
    g_assert_true(lc_cron_expression_matches("0 0 13 * 5", &the_13th));
    g_assert_true(lc_cron_expression_matches("0 0 13 * 5", &a_friday));
    g_assert_false(lc_cron_expression_matches("0 0 13 * 5", &neither));
}

/*
 * With one day field unrestricted the other decides, which is the AND
 * behaviour and is what almost every real expression relies on.  Without
 * this the OR above would make `0 0 1 * *` fire every day.
 */
static void
test_one_day_field_unrestricted_still_ands(void)
{
    struct tm the_first = at(2026, 4, 1, 0, 0);
    struct tm the_second = at(2026, 4, 2, 0, 0);
    struct tm a_monday = at(2026, 3, 16, 0, 0);
    struct tm a_tuesday = at(2026, 3, 17, 0, 0);

    g_assert_true(lc_cron_expression_matches("0 0 1 * *", &the_first));
    g_assert_false(lc_cron_expression_matches("0 0 1 * *", &the_second));

    g_assert_true(lc_cron_expression_matches("0 0 * * 1", &a_monday));
    g_assert_false(lc_cron_expression_matches("0 0 * * 1", &a_tuesday));
}

/*
 * 7 is Sunday, as well as 0.  Every crontab(5) says so, and the field
 * was bounded 0..6 -- so `0 9 * * 7` never fired at all, and `1-7`
 * silently excluded the day it was written to include.
 */
static void
test_seven_is_sunday(void)
{
    struct tm sunday = at(2026, 3, 15, 9, 0);
    struct tm monday = at(2026, 3, 16, 9, 0);

    g_assert_true(lc_cron_expression_matches("0 9 * * 7", &sunday));
    g_assert_false(lc_cron_expression_matches("0 9 * * 7", &monday));

    /* And 0 keeps working, since both spellings are legal. */
    g_assert_true(lc_cron_expression_matches("0 9 * * 0", &sunday));

    /* A range that ends at 7 includes Sunday. */
    g_assert_true(lc_cron_expression_matches("0 9 * * 1-7", &sunday));
    g_assert_true(lc_cron_expression_matches("0 9 * * 1-7", &monday));
}

/*
 * A range that wraps, with a step: walked on past the end of the field and
 * round.  It passed lc_cron_expression_check() and matched nothing, and
 * "0-7" was Sunday alone.
 */
static void
test_wrapped_range_with_a_step(void)
{
    static const struct {
        const gchar *weekdays;
        const gchar *runs;        /* Sunday to Saturday */
    } days[] = {
        { "1-7/2",   "YY.Y.Y." },
        { "5-7/1",   "Y....YY" },
        { "FRI-MON/2", "Y....Y." },
        { "0-7/2",   "Y.Y.Y.Y" },
        { "0-7",     "YYYYYYY" },
        { "1-7",     "YYYYYYY" },
        { "5-1",     "YY...YY" },
        { "7-2",     "YYY...." },
        { "7-7",     "Y......" },
        { "1-5/2",   ".Y.Y.Y." },
        { "*/3",     "Y..Y..Y" },
    };
    guint i;
    gint n;

    for (i = 0; i < G_N_ELEMENTS(days); i++) {
        g_autofree gchar *expr = g_strdup_printf("0 9 * * %s", days[i].weekdays);

        g_assert_true(lc_cron_expression_check(expr, NULL));
        for (n = 0; n < 7; n++) {
            struct tm day = at(2026, 3, 15 + n, 9, 0);   /* the 15th: Sunday */

            g_test_message("%s, weekday %d", expr, n);
            g_assert_cmpint(day.tm_wday, ==, n);
            g_assert_cmpint(lc_cron_expression_matches(expr, &day), ==,
                            days[i].runs[n] == 'Y');
        }
    }

    for (n = 0; n < 24; n++) {
        struct tm hour = at(2026, 3, 15, n, 0);

        g_assert_cmpint(lc_cron_expression_matches("0 22-6/2 * * *", &hour), ==,
                        n % 2 == 0 && (n >= 22 || n <= 6));
        g_assert_cmpint(lc_cron_expression_matches("0 22-6 * * *", &hour), ==,
                        n >= 22 || n <= 6);
    }
}

/*
 * Three-letter names, and the reason this one is worse than the others:
 * an unparseable field fell through to g_ascii_strtoll(), which returns
 * 0 -- so MON matched *Sunday* and JAN matched nothing at all.  A name
 * that fires on the wrong day is worse than one that never fires,
 * because only the second is noticed.
 */
static void
test_month_and_day_names(void)
{
    struct tm monday = at(2026, 3, 16, 9, 0);
    struct tm sunday = at(2026, 3, 15, 9, 0);
    struct tm new_year = at(2026, 1, 1, 9, 0);
    struct tm july = at(2026, 7, 1, 9, 0);

    g_assert_true(lc_cron_expression_matches("0 9 * * MON", &monday));
    g_assert_false(lc_cron_expression_matches("0 9 * * MON", &sunday));

    /* Case-insensitive, as crontab(5) specifies. */
    g_assert_true(lc_cron_expression_matches("0 9 * * mon", &monday));
    g_assert_true(lc_cron_expression_matches("0 9 * * Sun", &sunday));

    g_assert_true(lc_cron_expression_matches("0 9 1 JAN *", &new_year));
    g_assert_false(lc_cron_expression_matches("0 9 1 JAN *", &july));

    /* Names in a range, which crontab(5) also allows. */
    g_assert_true(lc_cron_expression_matches("0 9 * * MON-FRI", &monday));
    g_assert_false(lc_cron_expression_matches("0 9 * * MON-FRI", &sunday));
}

/*
 * And a field that is not a number and not a known name is an error, not
 * a zero.  Falling through to strtoll is what made MON mean Sunday, so a
 * typo must refuse rather than select a different working behaviour that
 * no message can describe.
 */
static void
test_an_unparseable_field_does_not_become_zero(void)
{
    struct tm sunday = at(2026, 3, 15, 0, 0);
    struct tm january = at(2026, 1, 1, 0, 0);
    g_autoptr(GError) error = NULL;

    /*
     * The matcher refuses silently -- it runs once a minute, so a
     * warning there would be a log line a minute for as long as the
     * typo lives.
     */
    g_assert_false(lc_cron_expression_matches("0 0 * * nonsense", &sunday));
    g_assert_false(lc_cron_expression_matches("0 0 1 Smarch *", &january));

    /* And the check says why, naming the field and the expression. */
    g_assert_false(lc_cron_expression_check("0 0 * * nonsense", &error));
    g_assert_nonnull(error);
    g_assert_nonnull(strstr(error->message, "nonsense"));
    g_assert_nonnull(strstr(error->message, "day-of-week"));
    g_clear_error(&error);

    g_assert_false(lc_cron_expression_check("0 0 1 Smarch *", &error));
    g_assert_nonnull(error);
    g_assert_nonnull(strstr(error->message, "month"));
    g_clear_error(&error);

    /* Wrong arity is named too, rather than reported as a bad field. */
    g_assert_false(lc_cron_expression_check("0 0 * *", &error));
    g_assert_nonnull(error);
    g_clear_error(&error);

    /* Everything the matcher accepts, the check accepts. */
    g_assert_true(lc_cron_expression_check("*/15 9-17 13 JAN MON-FRI",
                                           &error));
    g_assert_no_error(error);
    g_assert_true(lc_cron_expression_check("0 0 * * 7", &error));
    g_assert_no_error(error);
}

/* The ordinary forms, so the fixes above cannot quietly break them. */
static void
test_the_ordinary_forms_still_match(void)
{
    struct tm quarter_past = at(2026, 3, 16, 9, 15);

    g_assert_true(lc_cron_expression_matches("* * * * *", &quarter_past));
    g_assert_true(lc_cron_expression_matches("15 9 * * *", &quarter_past));
    g_assert_true(lc_cron_expression_matches("15 9 16 3 *", &quarter_past));
    g_assert_true(lc_cron_expression_matches("*/15 * * * *", &quarter_past));
    g_assert_true(lc_cron_expression_matches("0,15,30 * * * *",
                                             &quarter_past));
    g_assert_true(lc_cron_expression_matches("10-20 * * * *",
                                             &quarter_past));

    g_assert_false(lc_cron_expression_matches("16 9 * * *", &quarter_past));
    g_assert_false(lc_cron_expression_matches("*/20 * * * *",
                                              &quarter_past));
}

static void
on_triggered_count(
    LcCronScheduler *sched,
    LcCronJob       *job,
    gpointer         user_data
){
    (void)sched;
    (void)job;
    (*(guint *)user_data)++;
}

/*
 * The minute tick evaluates a minute once (VENTURE #830).  Its timer
 * is second-granular, so a tick that fired at 00.2 and re-armed for
 * 60 s could fire again at 59.8 of the same minute, and every job
 * scheduled for that minute ran twice.
 */
static void
test_minute_tick_fires_once_per_minute(void)
{
    g_autoptr(LcCronScheduler) sched = lc_cron_scheduler_new();
    LcCronJob *job;
    guint fired = 0;
    /* A minute boundary in every time zone: offsets are whole minutes. */
    gint64 t = 1767225600;

    job = lc_cron_job_new("every-minute", 0, "* * * * *",
                          LC_CRON_PAYLOAD_SHELL_COMMAND, "true", TRUE,
                          NULL, NULL, NULL, FALSE, NULL);
    lc_cron_scheduler_add_job(sched, job);
    lc_cron_job_free(job);
    g_signal_connect(sched, "job-triggered",
                     G_CALLBACK(on_triggered_count), &fired);

    lc_cron_scheduler_test_tick_at(sched, t);
    g_assert_cmpuint(fired, ==, 1);
    /* The early re-fire, still the same minute. */
    lc_cron_scheduler_test_tick_at(sched, t + 59);
    g_assert_cmpuint(fired, ==, 1);
    /* The next minute fires. */
    lc_cron_scheduler_test_tick_at(sched, t + 60);
    g_assert_cmpuint(fired, ==, 2);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/cron-scheduler/minute-tick-fires-once-per-minute",
                    test_minute_tick_fires_once_per_minute);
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

    g_test_add_func("/cron-expression/both-day-fields-is-an-or",
                    test_both_day_fields_restricted_is_an_or);
    g_test_add_func("/cron-expression/one-day-field-still-ands",
                    test_one_day_field_unrestricted_still_ands);
    g_test_add_func("/cron-scheduler/wrapped-range-with-a-step",
                    test_wrapped_range_with_a_step);
    g_test_add_func("/cron-expression/seven-is-sunday",
                    test_seven_is_sunday);
    g_test_add_func("/cron-expression/month-and-day-names",
                    test_month_and_day_names);
    g_test_add_func("/cron-expression/unparseable-field-refuses",
                    test_an_unparseable_field_does_not_become_zero);
    g_test_add_func("/cron-expression/ordinary-forms",
                    test_the_ordinary_forms_still_match);

    return g_test_run();
}
