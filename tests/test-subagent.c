/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-subagent.c - Unit tests for LcSubagent persistent-worker
 *                   registry.  These tests are TDD-driven and are
 *                   written *before* the implementation.  They cover:
 *
 *   - opt-in gate (enabled:FALSE → DISABLED on every mutator)
 *   - dispatch creates state file + spawns the worker
 *   - status reports DONE after the worker exits
 *   - result returns the worker's captured stdout+stderr
 *   - exit_code is preserved through the .done sentinel
 *   - status reports RUNNING for a long-running worker
 *   - list returns every dispatched job id
 *   - reap removes terminal jobs and respects ttl
 *   - max_concurrent_jobs ceiling is enforced
 *   - status NOT_FOUND for an unknown id
 *   - DEAD reconciliation when pid is gone with no sentinel
 *   - cross-process persistence — a fresh LcSubagent handle pointed
 *     at the same state_dir picks up the prior dispatch (this is the
 *     property that makes the feature *useful* across reply cycles)
 *   - status_to_string maps every enum value
 *
 * The tests use a per-test tmpdir under g_get_tmp_dir() so they can
 * run in parallel and from CI.  Workers are simple shell snippets so
 * the tests need nothing but bash.
 */

#include "libreclaw.h"

#include <glib/gstdio.h>
#include <cmark.h>
#include <sys/types.h>
#include <signal.h>
#include <unistd.h>

/* ──────────────────────────────────────────────────────────── */
/* Fixture helpers                                              */
/* ──────────────────────────────────────────────────────────── */

typedef struct {
    gchar *state_dir;
} Fixture;

static void
fixture_setup(Fixture       *f,
              gconstpointer  user_data)
{
    g_autofree gchar *tmpl = NULL;

    (void)user_data;

    tmpl = g_build_filename(g_get_tmp_dir(),
                            "lc-subagent-test-XXXXXX",
                            NULL);
    f->state_dir = g_mkdtemp(g_strdup(tmpl));
    g_assert_nonnull(f->state_dir);
}

static void
fixture_teardown(Fixture       *f,
                 gconstpointer  user_data)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *cmd = NULL;
    gint exit_status = 0;

    (void)user_data;

    /* Recursive delete via /bin/rm — keep test code small. */
    cmd = g_strdup_printf("rm -rf -- '%s'", f->state_dir);
    g_spawn_command_line_sync(cmd, NULL, NULL, &exit_status, &error);
    g_free(f->state_dir);
    f->state_dir = NULL;
}

/* Spin-wait for status DONE or DEAD, capped at @deadline_ms. */
static LcSubagentStatus
wait_terminal(LcSubagent  *agent,
              const gchar *job_id,
              guint        deadline_ms)
{
    guint elapsed = 0;
    const guint step = 25;
    LcSubagentStatus status = LC_SUBAGENT_STATUS_RUNNING;
    GError *error = NULL;

    while (elapsed < deadline_ms) {
        g_assert_true(lc_subagent_status(agent, job_id, &status, &error));
        g_assert_no_error(error);
        if (status == LC_SUBAGENT_STATUS_DONE ||
            status == LC_SUBAGENT_STATUS_DEAD)
            return status;
        g_usleep((gulong)step * 1000);
        elapsed += step;
    }
    g_test_fail_printf("timed out waiting for job %s to reach terminal "
                       "status (last seen: %s)",
                       job_id,
                       lc_subagent_status_to_string(status));
    return status;
}

/* ──────────────────────────────────────────────────────────── */
/* Tests                                                        */
/* ──────────────────────────────────────────────────────────── */

/* ---- VENTURE #886: a job is announced once, across restarts ---- */

static void
count_completed(LcSubagent *agent, LcSubagentJob *job, gpointer user_data)
{
    (void)agent;
    (void)job;
    (*(guint *)user_data)++;
}

static gboolean
flag_set(gpointer user_data)
{
    *(gboolean *)user_data = TRUE;
    return G_SOURCE_REMOVE;
}

/* Runs the default context for @ms, so a watch's first sweep runs. */
static void
run_for_ms(guint ms)
{
    gboolean done = FALSE;

    g_timeout_add(ms, flag_set, &done);
    while (!done)
        g_main_context_iteration(NULL, TRUE);
}

/*
 * The announced set lived only in memory, so the first sweep of a new
 * process re-emitted ::job-completed for every finished job not yet
 * reaped -- reposting its result, auditing it and billing its tokens
 * again after every restart.  A second LcSubagent on the same state
 * directory stands in for the restarted process.
 */
static void
test_announced_once_across_restarts(Fixture       *f,
                                    gconstpointer  user_data)
{
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    LcSubagent *first;
    LcSubagent *second;
    guint seen_first = 0;
    guint seen_second = 0;

    (void)user_data;

    first = lc_subagent_new(TRUE, f->state_dir, 0);
    job_id = lc_subagent_dispatch(first, "true", &err);
    g_assert_no_error(err);
    g_assert_cmpint(wait_terminal(first, job_id, 5000), ==,
                    LC_SUBAGENT_STATUS_DONE);

    g_signal_connect(first, "job-completed",
                     G_CALLBACK(count_completed), &seen_first);
    g_assert_true(lc_subagent_start_watch(first, 60, &err));
    g_assert_no_error(err);
    run_for_ms(300);
    g_assert_cmpuint(seen_first, ==, 1);
    lc_subagent_stop_watch(first);
    g_object_unref(first);

    second = lc_subagent_new(TRUE, f->state_dir, 0);
    g_signal_connect(second, "job-completed",
                     G_CALLBACK(count_completed), &seen_second);
    g_assert_true(lc_subagent_start_watch(second, 60, &err));
    g_assert_no_error(err);
    run_for_ms(300);
    g_assert_cmpuint(seen_second, ==, 0);

    /* reaping takes the sentinel with the job */
    g_assert_true(lc_subagent_reap(second, 0, NULL, &err));
    g_assert_no_error(err);
    {
        g_autofree gchar *sentinel = g_strdup_printf(
            "%s/jobs/%s.announced", f->state_dir, job_id);

        g_assert_false(g_file_test(sentinel, G_FILE_TEST_EXISTS));
    }
    lc_subagent_stop_watch(second);
    g_object_unref(second);
}

/* ---- 0.24.0: routing metadata and job descriptors ---- */

/* dispatch_full persists the routing metadata that lets the daemon
 * deliver a finished job's output back where it was asked for. */
static void
test_dispatch_full_records_origin(Fixture       *f,
                                  gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autoptr(LcSubagentJob) job = NULL;

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 0);

    job_id = lc_subagent_dispatch_full(agent,
                                       "echo routed",
                                       "a friendly label",
                                       "matrix",
                                       "!room:example.com",
                                       "$thread123",
                                       "matrix:!room:example.com",
                                       &err);
    g_assert_no_error(err);
    g_assert_nonnull(job_id);

    g_assert_cmpint(wait_terminal(agent, job_id, 5000), ==,
                    LC_SUBAGENT_STATUS_DONE);

    job = lc_subagent_get_job(agent, job_id, &err);
    g_assert_no_error(err);
    g_assert_nonnull(job);

    g_assert_cmpstr(lc_subagent_job_get_id(job), ==, job_id);
    g_assert_cmpstr(lc_subagent_job_get_command(job), ==, "echo routed");
    g_assert_cmpstr(lc_subagent_job_get_label(job), ==, "a friendly label");
    g_assert_cmpstr(lc_subagent_job_get_origin_channel(job), ==, "matrix");
    g_assert_cmpstr(lc_subagent_job_get_origin_room(job), ==,
                    "!room:example.com");
    g_assert_cmpstr(lc_subagent_job_get_origin_thread(job), ==, "$thread123");
    g_assert_cmpstr(lc_subagent_job_get_session_key(job), ==,
                    "matrix:!room:example.com");
    g_assert_cmpint(lc_subagent_job_get_status(job), ==,
                    LC_SUBAGENT_STATUS_DONE);
    g_assert_cmpint(lc_subagent_job_get_exit_code(job), ==, 0);
    g_assert_cmpint(lc_subagent_job_get_started_at(job), >, 0);
}

/* A job dispatched through the plain entry point has no origin, and
 * every optional accessor must report NULL rather than "". */
static void
test_get_job_without_metadata(Fixture       *f,
                              gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autoptr(LcSubagentJob) job = NULL;

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 0);

    job_id = lc_subagent_dispatch(agent, "exit 3", &err);
    g_assert_no_error(err);
    g_assert_cmpint(wait_terminal(agent, job_id, 5000), ==,
                    LC_SUBAGENT_STATUS_DONE);

    job = lc_subagent_get_job(agent, job_id, &err);
    g_assert_no_error(err);
    g_assert_nonnull(job);

    g_assert_null(lc_subagent_job_get_label(job));
    g_assert_null(lc_subagent_job_get_origin_channel(job));
    g_assert_null(lc_subagent_job_get_origin_room(job));
    g_assert_null(lc_subagent_job_get_origin_thread(job));
    g_assert_null(lc_subagent_job_get_session_key(job));
    g_assert_cmpint(lc_subagent_job_get_exit_code(job), ==, 3);
}

static void
test_list_jobs_returns_descriptors(Fixture       *f,
                                   gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *a = NULL, *b = NULL;
    g_autoptr(GPtrArray) jobs = NULL;
    guint i;
    gboolean saw_a = FALSE, saw_b = FALSE;

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 0);

    a = lc_subagent_dispatch_full(agent, "echo one", "one",
                                  "local", NULL, NULL, NULL, &err);
    g_assert_no_error(err);
    b = lc_subagent_dispatch_full(agent, "echo two", "two",
                                  "local", NULL, NULL, NULL, &err);
    g_assert_no_error(err);

    wait_terminal(agent, a, 5000);
    wait_terminal(agent, b, 5000);

    jobs = lc_subagent_list_jobs(agent, &err);
    g_assert_no_error(err);
    g_assert_nonnull(jobs);
    g_assert_cmpuint(jobs->len, ==, 2);

    for (i = 0; i < jobs->len; i++) {
        LcSubagentJob *job = g_ptr_array_index(jobs, i);

        if (g_strcmp0(lc_subagent_job_get_id(job), a) == 0) {
            saw_a = TRUE;
            g_assert_cmpstr(lc_subagent_job_get_label(job), ==, "one");
        } else if (g_strcmp0(lc_subagent_job_get_id(job), b) == 0) {
            saw_b = TRUE;
            g_assert_cmpstr(lc_subagent_job_get_label(job), ==, "two");
        }
    }
    g_assert_true(saw_a);
    g_assert_true(saw_b);
}

static void
test_job_copy_is_deep(Fixture       *f,
                      gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autoptr(LcSubagentJob) job = NULL;
    g_autoptr(LcSubagentJob) copy = NULL;

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 0);

    job_id = lc_subagent_dispatch_full(agent, "true", "label",
                                       "matrix", "!r:x", "$t", "sk", &err);
    g_assert_no_error(err);
    wait_terminal(agent, job_id, 5000);

    job = lc_subagent_get_job(agent, job_id, &err);
    g_assert_no_error(err);

    copy = lc_subagent_job_copy(job);
    g_assert_nonnull(copy);
    g_assert_true(copy != job);

    /* Distinct allocations, equal contents. */
    g_assert_true(lc_subagent_job_get_id(copy) !=
                  lc_subagent_job_get_id(job));
    g_assert_cmpstr(lc_subagent_job_get_id(copy), ==,
                    lc_subagent_job_get_id(job));
    g_assert_cmpstr(lc_subagent_job_get_label(copy), ==, "label");
    g_assert_cmpstr(lc_subagent_job_get_origin_channel(copy), ==, "matrix");
    g_assert_cmpint(lc_subagent_job_get_status(copy), ==,
                    lc_subagent_job_get_status(job));

    g_assert_null(lc_subagent_job_copy(NULL));
}

static void
test_job_free_null(Fixture       *f,
                   gconstpointer  user_data)
{
    (void)f;
    (void)user_data;

    lc_subagent_job_free(NULL);
}

/*
 * The cap counts registry membership, so finished-but-unreaped jobs
 * used to wedge dispatch permanently once the daemon started
 * dispatching on its own.  Dispatch must now reclaim expired terminal
 * jobs and proceed.
 */
static void
test_dispatch_reclaims_at_cap(Fixture       *f,
                              gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *a = NULL, *b = NULL, *c = NULL;

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 2);
    /* TTL 0 => every terminal job is immediately reclaimable. */
    lc_subagent_set_job_ttl_seconds(agent, 0);

    a = lc_subagent_dispatch(agent, "true", &err);
    g_assert_no_error(err);
    b = lc_subagent_dispatch(agent, "true", &err);
    g_assert_no_error(err);

    g_assert_cmpint(wait_terminal(agent, a, 5000), ==,
                    LC_SUBAGENT_STATUS_DONE);
    g_assert_cmpint(wait_terminal(agent, b, 5000), ==,
                    LC_SUBAGENT_STATUS_DONE);

    /* At the cap, but both jobs are terminal and expired. */
    c = lc_subagent_dispatch(agent, "true", &err);
    g_assert_no_error(err);
    g_assert_nonnull(c);
}

/*
 * Records written before 0.24.0 have only {id,pid,command,started_at}.
 * They must still load, with the new fields reported as NULL.
 */
static void
test_legacy_state_file_readable(Fixture       *f,
                                gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *jobs_dir = NULL;
    g_autofree gchar *state_path = NULL;
    g_autofree gchar *out_path = NULL;
    g_autofree gchar *done_path = NULL;
    g_autofree gchar *json = NULL;
    g_autoptr(LcSubagentJob) job = NULL;
    const gchar *fake_id = "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee";

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 0);

    jobs_dir = g_build_filename(f->state_dir, "jobs", NULL);
    g_assert_cmpint(g_mkdir_with_parents(jobs_dir, 0700), ==, 0);

    state_path = g_strdup_printf("%s/%s.json", jobs_dir, fake_id);
    out_path   = g_strdup_printf("%s/%s.out",  jobs_dir, fake_id);
    done_path  = g_strdup_printf("%s/%s.done", jobs_dir, fake_id);

    json = g_strdup_printf(
        "{\"id\":\"%s\",\"pid\":1,\"command\":\"echo legacy\","
        "\"started_at\":1700000000}", fake_id);

    g_assert_true(g_file_set_contents(state_path, json, -1, &err));
    g_assert_no_error(err);
    g_assert_true(g_file_set_contents(out_path, "legacy\n", -1, &err));
    g_assert_no_error(err);
    g_assert_true(g_file_set_contents(done_path, "0\n", -1, &err));
    g_assert_no_error(err);

    job = lc_subagent_get_job(agent, fake_id, &err);
    g_assert_no_error(err);
    g_assert_nonnull(job);

    g_assert_cmpstr(lc_subagent_job_get_command(job), ==, "echo legacy");
    g_assert_cmpint(lc_subagent_job_get_started_at(job), ==, 1700000000);
    g_assert_cmpint(lc_subagent_job_get_status(job), ==,
                    LC_SUBAGENT_STATUS_DONE);
    g_assert_null(lc_subagent_job_get_origin_channel(job));
    g_assert_null(lc_subagent_job_get_label(job));
}

/*
 * A pid is not a process: the number of a worker that is gone may be
 * another program's by now, after a reboot above all.
 */
static void
test_reused_pid_is_not_running(Fixture *f, gconstpointer user_data)
{
    g_autoptr(LcSubagent) agent = lc_subagent_new(TRUE, f->state_dir, 0);
    g_autofree gchar *jobs_dir = g_build_filename(f->state_dir, "jobs", NULL);
    const gchar *id = "aaaaaaaa-bbbb-cccc-dddd-ffffffffffff";
    g_autofree gchar *path = g_strdup_printf("%s/%s.json", jobs_dir, id);
    static const struct {
        const gchar      *start;
        LcSubagentStatus  status;
    } cases[] = {
        /* written before 0.47.0, which did not say */
        { "", LC_SUBAGENT_STATUS_RUNNING },
        { ",\"pid_start\":0", LC_SUBAGENT_STATUS_RUNNING },
        { ",\"pid_start\":1", LC_SUBAGENT_STATUS_DEAD },
    };
    guint i;

    (void)user_data;

    if (!g_file_test("/proc/self/stat", G_FILE_TEST_EXISTS)) {
        g_test_skip("no /proc");
        return;
    }

    g_assert_cmpint(g_mkdir_with_parents(jobs_dir, 0700), ==, 0);
    for (i = 0; i < G_N_ELEMENTS(cases); i++) {
        g_autoptr(LcSubagentJob) job = NULL;
        g_autoptr(GError) err = NULL;
        g_autofree gchar *json = g_strdup_printf(
            "{\"id\":\"%s\",\"pid\":%d,\"command\":\"echo\","
            "\"started_at\":1700000000%s}", id, (gint)getpid(),
            cases[i].start);

        g_assert_true(g_file_set_contents(path, json, -1, NULL));
        job = lc_subagent_get_job(agent, id, &err);
        g_assert_no_error(err);
        g_assert_cmpint(lc_subagent_job_get_status(job), ==,
                        cases[i].status);
    }
}

static void
test_ttl_accessors(Fixture       *f,
                   gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 0);

    g_assert_cmpuint((guint)lc_subagent_get_job_ttl_seconds(agent), ==, 0);

    lc_subagent_set_job_ttl_seconds(agent, 900);
    g_assert_cmpuint((guint)lc_subagent_get_job_ttl_seconds(agent), ==, 900);
}

static void
test_opt_in_gate(Fixture       *f,
                 gconstpointer  user_data)
{
    g_autoptr(LcSubagent) disabled = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autoptr(GPtrArray) list = NULL;
    guint reaped = 0;

    (void)user_data;

    disabled = lc_subagent_new(FALSE, f->state_dir, 4);
    g_assert_nonnull(disabled);
    g_assert_false(lc_subagent_is_enabled(disabled));

    job_id = lc_subagent_dispatch(disabled, "true", &err);
    g_assert_null(job_id);
    g_assert_error(err, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_DISABLED);
    g_clear_error(&err);

    list = lc_subagent_list(disabled, &err);
    g_assert_null(list);
    g_assert_error(err, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_DISABLED);
    g_clear_error(&err);

    g_assert_false(lc_subagent_reap(disabled, 0, &reaped, &err));
    g_assert_error(err, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_DISABLED);
    g_clear_error(&err);
}

static void
test_dispatch_and_done(Fixture       *f,
                       gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autofree gchar *result = NULL;
    LcSubagentStatus status = LC_SUBAGENT_STATUS_RUNNING;
    gint exit_code = -1;

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 4);
    g_assert_nonnull(agent);
    g_assert_true(lc_subagent_is_enabled(agent));

    job_id = lc_subagent_dispatch(
        agent,
        "printf hello-from-worker; printf err >&2; exit 0",
        &err);
    g_assert_no_error(err);
    g_assert_nonnull(job_id);
    g_assert_cmpuint(strlen(job_id), >, 0);

    status = wait_terminal(agent, job_id, 5000);
    g_assert_cmpint(status, ==, LC_SUBAGENT_STATUS_DONE);

    result = lc_subagent_result(agent, job_id, &err);
    g_assert_no_error(err);
    g_assert_nonnull(result);
    g_assert_nonnull(g_strstr_len(result, -1, "hello-from-worker"));
    g_assert_nonnull(g_strstr_len(result, -1, "err"));

    g_assert_true(lc_subagent_exit_code(agent, job_id, &exit_code, &err));
    g_assert_no_error(err);
    g_assert_cmpint(exit_code, ==, 0);
}

static void
test_exit_code_nonzero(Fixture       *f,
                       gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    LcSubagentStatus status = LC_SUBAGENT_STATUS_RUNNING;
    gint exit_code = -1;

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 0 /* unlimited */);

    job_id = lc_subagent_dispatch(agent, "exit 7", &err);
    g_assert_no_error(err);

    status = wait_terminal(agent, job_id, 5000);
    g_assert_cmpint(status, ==, LC_SUBAGENT_STATUS_DONE);

    g_assert_true(lc_subagent_exit_code(agent, job_id, &exit_code, &err));
    g_assert_cmpint(exit_code, ==, 7);
}

static void
test_status_running_long_job(Fixture       *f,
                             gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    LcSubagentStatus status = LC_SUBAGENT_STATUS_DONE;

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 0);

    /* Sleep long enough that the next status query catches RUNNING. */
    job_id = lc_subagent_dispatch(agent, "sleep 2; exit 0", &err);
    g_assert_no_error(err);

    g_assert_true(lc_subagent_status(agent, job_id, &status, &err));
    g_assert_no_error(err);
    g_assert_cmpint(status, ==, LC_SUBAGENT_STATUS_RUNNING);

    /* Now wait for it to finish cleanly. */
    status = wait_terminal(agent, job_id, 5000);
    g_assert_cmpint(status, ==, LC_SUBAGENT_STATUS_DONE);
}

static void
test_status_not_found(Fixture       *f,
                      gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    LcSubagentStatus status = LC_SUBAGENT_STATUS_RUNNING;

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 0);

    /* A well-formed (UUID-shaped) id that simply doesn't exist on disk
     * must report NOT_FOUND.  (A malformed id is a different case —
     * INVALID_ARG — see test_status_rejects_malformed_job_id.) */
    g_assert_false(lc_subagent_status(agent,
                                      "deadbeef-0000-0000-0000-000000000000",
                                      &status,
                                      &err));
    g_assert_error(err, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_NOT_FOUND);
}

/*
 * A malformed / path-traversal job id must be rejected with
 * INVALID_ARG before any filesystem access — it must not be allowed to
 * build a path outside jobs_dir.  Exercises status(), result() and
 * exit_code() on the same hostile ids.
 */
static void
test_rejects_malformed_job_id(Fixture       *f,
                              gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    LcSubagentStatus status = LC_SUBAGENT_STATUS_RUNNING;
    guint i;
    static const gchar *const bad_ids[] = {
        "../../etc/passwd",
        "..",
        "a/b",
        "abc.def",
        "name with spaces",
        "zzzz",                  /* non-hex letters */
        "",
        NULL
    };

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 0);

    for (i = 0; bad_ids[i] != NULL; i++) {
        g_autoptr(GError) e1 = NULL;
        g_autoptr(GError) e2 = NULL;
        g_autoptr(GError) e3 = NULL;
        gchar *res;
        gint code = 0;

        g_assert_false(lc_subagent_status(agent, bad_ids[i], &status, &e1));
        g_assert_error(e1, LC_SUBAGENT_ERROR,
                       LC_SUBAGENT_ERROR_INVALID_ARG);

        res = lc_subagent_result(agent, bad_ids[i], &e2);
        g_assert_null(res);
        g_assert_error(e2, LC_SUBAGENT_ERROR,
                       LC_SUBAGENT_ERROR_INVALID_ARG);

        g_assert_false(lc_subagent_exit_code(agent, bad_ids[i], &code, &e3));
        g_assert_error(e3, LC_SUBAGENT_ERROR,
                       LC_SUBAGENT_ERROR_INVALID_ARG);
    }
}

static void
test_list_returns_all_ids(Fixture       *f,
                          gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *a = NULL;
    g_autofree gchar *b = NULL;
    g_autofree gchar *c = NULL;
    g_autoptr(GPtrArray) ids = NULL;
    gboolean saw_a = FALSE, saw_b = FALSE, saw_c = FALSE;
    guint i;

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 0);

    a = lc_subagent_dispatch(agent, "true",  &err); g_assert_no_error(err);
    b = lc_subagent_dispatch(agent, "false", &err); g_assert_no_error(err);
    c = lc_subagent_dispatch(agent, "true",  &err); g_assert_no_error(err);

    ids = lc_subagent_list(agent, &err);
    g_assert_no_error(err);
    g_assert_nonnull(ids);
    g_assert_cmpuint(ids->len, ==, 3);

    for (i = 0; i < ids->len; i++) {
        const gchar *id = g_ptr_array_index(ids, i);
        if (g_strcmp0(id, a) == 0) saw_a = TRUE;
        if (g_strcmp0(id, b) == 0) saw_b = TRUE;
        if (g_strcmp0(id, c) == 0) saw_c = TRUE;
    }
    g_assert_true(saw_a);
    g_assert_true(saw_b);
    g_assert_true(saw_c);
}

/*
 * Reaping a finished worker waits until its zombie is collected.
 * Inside a clawtilla agent container PID 1 is `sleep infinity`, which
 * never reaps, so the child stays a zombie and this test fails.  That
 * is the container-init bug (VENTURE #20), not a libreclaw regression.
 * /proc/1/comm == "sleep" is that container; a real init (systemd,
 * catatonit) does not have that comm.
 */
static gboolean
pid1_reaps(void)
{
    gchar *comm = NULL;
    gboolean reaps = TRUE;

    if (!g_file_get_contents("/proc/1/comm", &comm, NULL, NULL))
        return TRUE;
    g_strstrip(comm);
    if (g_strcmp0(comm, "sleep") == 0)
        reaps = FALSE;
    g_free(comm);
    return reaps;
}

static void
test_reap_terminal_jobs(Fixture       *f,
                        gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *fast = NULL;
    g_autofree gchar *slow = NULL;
    g_autoptr(GPtrArray) before = NULL;
    g_autoptr(GPtrArray) after = NULL;
    guint reaped = 0;
    LcSubagentStatus status = LC_SUBAGENT_STATUS_RUNNING;

    (void)user_data;

    if (!pid1_reaps()) {
        g_test_skip("PID 1 is sleep and does not reap zombies "
                    "(clawtilla container-init, VENTURE #20)");
        return;
    }

    agent = lc_subagent_new(TRUE, f->state_dir, 0);

    fast = lc_subagent_dispatch(agent, "exit 0", &err); g_assert_no_error(err);
    slow = lc_subagent_dispatch(agent, "sleep 5", &err); g_assert_no_error(err);

    /* Let the fast worker reach DONE. */
    status = wait_terminal(agent, fast, 5000);
    g_assert_cmpint(status, ==, LC_SUBAGENT_STATUS_DONE);

    before = lc_subagent_list(agent, &err);
    g_assert_no_error(err);
    g_assert_cmpuint(before->len, ==, 2);

    g_assert_true(lc_subagent_reap(agent, 0, &reaped, &err));
    g_assert_no_error(err);
    g_assert_cmpuint(reaped, ==, 1);

    after = lc_subagent_list(agent, &err);
    g_assert_no_error(err);
    g_assert_cmpuint(after->len, ==, 1);
    g_assert_cmpstr(g_ptr_array_index(after, 0), ==, slow);

    /* Reap the slow worker by killing it through the registry's
     * record then running reap.  We kill its pid directly. */
    {
        g_autofree gchar *state_path = NULL;
        g_autofree gchar *contents = NULL;
        gsize len = 0;
        gchar *needle;

        state_path = g_strdup_printf("%s/jobs/%s.json", f->state_dir, slow);
        g_assert_true(g_file_get_contents(state_path, &contents, &len, NULL));
        needle = g_strstr_len(contents, len, "\"pid\":");
        g_assert_nonnull(needle);
        {
            pid_t pid = (pid_t)g_ascii_strtoll(needle + 6, NULL, 10);
            g_assert_cmpint(pid, >, 0);
            (void)kill(pid, SIGTERM);
        }
    }
    /* Wait for slow to become DEAD or DONE. */
    status = wait_terminal(agent, slow, 5000);
    g_assert_cmpint(status, !=, LC_SUBAGENT_STATUS_RUNNING);

    reaped = 0;
    g_assert_true(lc_subagent_reap(agent, 0, &reaped, &err));
    g_assert_cmpuint(reaped, ==, 1);
}

static void
test_reap_respects_ttl(Fixture       *f,
                       gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autoptr(GPtrArray) ids = NULL;
    guint reaped = 0;
    LcSubagentStatus status = LC_SUBAGENT_STATUS_RUNNING;

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 0);
    job_id = lc_subagent_dispatch(agent, "exit 0", &err);
    g_assert_no_error(err);

    status = wait_terminal(agent, job_id, 5000);
    g_assert_cmpint(status, ==, LC_SUBAGENT_STATUS_DONE);

    /* TTL of one hour leaves the just-completed job alone. */
    g_assert_true(lc_subagent_reap(agent, 3600, &reaped, &err));
    g_assert_cmpuint(reaped, ==, 0);

    ids = lc_subagent_list(agent, &err);
    g_assert_cmpuint(ids->len, ==, 1);
}

static void
test_max_concurrent_jobs(Fixture       *f,
                         gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *a = NULL, *b = NULL, *c = NULL;

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 2);

    a = lc_subagent_dispatch(agent, "sleep 3", &err); g_assert_no_error(err);
    b = lc_subagent_dispatch(agent, "sleep 3", &err); g_assert_no_error(err);

    /* Third dispatch must be rejected with LIMIT, leaving no state. */
    c = lc_subagent_dispatch(agent, "sleep 3", &err);
    g_assert_null(c);
    g_assert_error(err, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_LIMIT);
}

/*
 * A finished prompt job leaves <id>.usage.json beside its state, and that
 * is not a job: with a limit of 2, one after another may run for ever, and
 * the list names each once.
 */
static void
test_finished_prompt_jobs_free_the_limit(Fixture       *f,
                                         gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autoptr(GPtrArray) ids = NULL;
    g_autofree gchar *worker = g_build_filename(f->state_dir, "worker", NULL);
    guint i;

    (void)user_data;

    /* Writes the usage file it was told to, as the real worker does. */
    g_assert_true(g_file_set_contents(worker,
        "#!/bin/sh\n"
        "while [ $# -gt 0 ]; do\n"
        "  case $1 in --usage-file) echo '{}' > \"$2\"; shift;; esac\n"
        "  shift\n"
        "done\n", -1, NULL));
    g_assert_cmpint(g_chmod(worker, 0700), ==, 0);
    g_setenv("LIBRECLAW_SUBAGENT_WORKER", worker, TRUE);

    agent = lc_subagent_new(TRUE, f->state_dir, 2);
    for (i = 0; i < 4; i++) {
        g_autofree gchar *id = lc_subagent_dispatch_prompt(
            agent, "hi", "m", NULL, NULL, NULL, NULL, NULL, FALSE, &err);
        g_autofree gchar *usage = NULL;

        g_assert_no_error(err);
        wait_terminal(agent, id, 5000);
        usage = g_strdup_printf("%s/jobs/%s.usage.json", f->state_dir, id);
        g_assert_true(g_file_test(usage, G_FILE_TEST_EXISTS));
    }

    ids = lc_subagent_list(agent, &err);
    g_assert_no_error(err);
    g_assert_cmpuint(ids->len, ==, 4);
    for (i = 0; i < ids->len; i++)
        g_assert_null(strchr(g_ptr_array_index(ids, i), '.'));
    g_unsetenv("LIBRECLAW_SUBAGENT_WORKER");
}

static void
test_dispatch_rejects_empty_command(Fixture       *f,
                                    gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 0);

    job_id = lc_subagent_dispatch(agent, "", &err);
    g_assert_null(job_id);
    g_assert_error(err, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_INVALID_ARG);
    g_clear_error(&err);

    job_id = lc_subagent_dispatch(agent, NULL, &err);
    g_assert_null(job_id);
    g_assert_error(err, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_INVALID_ARG);
}

static void
test_cross_process_persistence(Fixture       *f,
                               gconstpointer  user_data)
{
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autofree gchar *result = NULL;
    LcSubagentStatus status = LC_SUBAGENT_STATUS_RUNNING;

    (void)user_data;

    {
        g_autoptr(LcSubagent) agent_a = NULL;
        agent_a = lc_subagent_new(TRUE, f->state_dir, 0);
        job_id = lc_subagent_dispatch(
            agent_a,
            "printf cross-proc-output; exit 0",
            &err);
        g_assert_no_error(err);
    }
    /* agent_a is destroyed.  A fresh handle must see the job. */
    {
        g_autoptr(LcSubagent) agent_b = NULL;
        g_autoptr(GPtrArray) ids = NULL;

        agent_b = lc_subagent_new(TRUE, f->state_dir, 0);

        ids = lc_subagent_list(agent_b, &err);
        g_assert_no_error(err);
        g_assert_cmpuint(ids->len, ==, 1);
        g_assert_cmpstr(g_ptr_array_index(ids, 0), ==, job_id);

        status = wait_terminal(agent_b, job_id, 5000);
        g_assert_cmpint(status, ==, LC_SUBAGENT_STATUS_DONE);

        result = lc_subagent_result(agent_b, job_id, &err);
        g_assert_no_error(err);
        g_assert_cmpstr(result, ==, "cross-proc-output");
    }
}

static void
test_dead_when_pid_vanishes(Fixture       *f,
                            gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autofree gchar *state_path = NULL;
    g_autofree gchar *contents = NULL;
    gsize len = 0;
    pid_t pid = 0;
    gchar *needle;
    LcSubagentStatus status = LC_SUBAGENT_STATUS_RUNNING;

    (void)user_data;

    /*
     * Same container-init bug as test_reap_terminal_jobs.  The worker
     * is double-forked and reparented to PID 1.  After SIGKILL it is a
     * zombie, and pid_is_alive() uses kill(pid, 0), which still
     * succeeds for an unreaped zombie, so the status stays RUNNING.
     * PID 1 here is sleep and never reaps (VENTURE #20).
     */
    if (!pid1_reaps()) {
        g_test_skip("PID 1 is sleep and does not reap zombies "
                    "(clawtilla container-init, VENTURE #20)");
        return;
    }

    agent = lc_subagent_new(TRUE, f->state_dir, 0);

    /* Long-runner so we have time to SIGKILL it before it writes
     * the .done sentinel. */
    job_id = lc_subagent_dispatch(agent, "sleep 30", &err);
    g_assert_no_error(err);

    state_path = g_strdup_printf("%s/jobs/%s.json", f->state_dir, job_id);
    g_assert_true(g_file_get_contents(state_path, &contents, &len, NULL));
    needle = g_strstr_len(contents, len, "\"pid\":");
    g_assert_nonnull(needle);
    pid = (pid_t)g_ascii_strtoll(needle + 6, NULL, 10);
    g_assert_cmpint(pid, >, 0);

    /* SIGKILL avoids the bash trap from writing a .done sentinel. */
    g_assert_cmpint(kill(pid, SIGKILL), ==, 0);

    status = wait_terminal(agent, job_id, 5000);
    g_assert_cmpint(status, ==, LC_SUBAGENT_STATUS_DEAD);
}

static void
test_status_to_string(void)
{
    g_assert_cmpstr(lc_subagent_status_to_string(
        LC_SUBAGENT_STATUS_RUNNING), ==, "running");
    g_assert_cmpstr(lc_subagent_status_to_string(
        LC_SUBAGENT_STATUS_DONE),    ==, "done");
    g_assert_cmpstr(lc_subagent_status_to_string(
        LC_SUBAGENT_STATUS_DEAD),    ==, "dead");
}

/* state_dir with a single quote must not break the worker wrapper. */
/*
 * The worker writes its exit code on its own, after the job: a link put
 * under either name of that file is replaced, and what it leads to is not
 * touched.  The job itself has neither descriptor.
 */
static void
test_done_file_is_not_followed(Fixture       *f,
                               gconstpointer  user_data)
{
    static const gchar * const suffixes[] = { "done", "done.tmp" };
    g_autofree gchar *target = g_strdup_printf("%s/target", f->state_dir);
    guint i;

    (void)user_data;
    for (i = 0; i < G_N_ELEMENTS(suffixes); i++) {
        g_autoptr(LcSubagent) agent = lc_subagent_new(TRUE, f->state_dir, 0);
        g_autoptr(GError) err = NULL;
        g_autofree gchar *go = g_strdup_printf("%s/go%u", f->state_dir, i);
        g_autofree gchar *command = g_strdup_printf(
            "ls /proc/self/fd/3 /proc/self/fd/4 2>/dev/null | wc -l; "
            "while [ ! -e '%s' ]; do sleep 0.05; done; exit 7", go);
        g_autofree gchar *job_id = NULL;
        g_autofree gchar *planted = NULL;
        g_autofree gchar *text = NULL;
        g_autofree gchar *out = NULL;
        gint exit_code = -1;
        LcSubagentStatus status;

        g_assert_true(g_file_set_contents(target, "kept", -1, NULL));
        job_id = lc_subagent_dispatch(agent, command, &err);
        g_assert_no_error(err);
        planted = g_strdup_printf("%s/jobs/%s.%s", f->state_dir, job_id,
                                  suffixes[i]);
        g_unlink(planted);
        g_assert_cmpint(symlink(target, planted), ==, 0);
        g_assert_true(g_file_set_contents(go, "", 0, NULL));

        status = wait_terminal(agent, job_id, 5000);
        g_assert_true(g_file_get_contents(target, &text, NULL, NULL));
        g_assert_cmpstr(text, ==, "kept");
        if (i == 0) {
            g_assert_cmpint(status, ==, LC_SUBAGENT_STATUS_DONE);
            g_assert_true(lc_subagent_exit_code(agent, job_id, &exit_code,
                                                &err));
            g_assert_cmpint(exit_code, ==, 7);
            out = lc_subagent_result(agent, job_id, &err);
            g_assert_no_error(err);
            g_assert_true(g_str_has_prefix(out, "0"));
        }
    }
}

static void
test_quote_in_state_dir(Fixture       *f,
                        gconstpointer  user_data)
{
    g_autofree gchar *quoted_dir = NULL;
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autofree gchar *result = NULL;
    gint exit_code = -1;

    (void)user_data;

    quoted_dir = g_strdup_printf("%s/has'quote", f->state_dir);
    agent = lc_subagent_new(TRUE, quoted_dir, 4);

    job_id = lc_subagent_dispatch(agent,
        "echo quote-survived; exit 0", &err);
    g_assert_no_error(err);
    g_assert_nonnull(job_id);

    g_assert_cmpint(wait_terminal(agent, job_id, 5000),
                    ==, LC_SUBAGENT_STATUS_DONE);
    g_assert_true(lc_subagent_exit_code(agent, job_id, &exit_code, &err));
    g_assert_cmpint(exit_code, ==, 0);

    result = lc_subagent_result(agent, job_id, &err);
    g_assert_nonnull(result);
    g_assert_true(g_str_has_prefix(result, "quote-survived"));
}

/* result() while RUNNING returns empty string, not an error. */
static void
test_result_while_running(Fixture       *f,
                          gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autofree gchar *result = NULL;
    LcSubagentStatus status = LC_SUBAGENT_STATUS_RUNNING;

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 4);
    job_id = lc_subagent_dispatch(agent, "sleep 1", &err);
    g_assert_no_error(err);
    g_assert_nonnull(job_id);

    g_assert_true(lc_subagent_status(agent, job_id, &status, &err));
    g_assert_no_error(err);
    g_assert_cmpint(status, ==, LC_SUBAGENT_STATUS_RUNNING);

    result = lc_subagent_result(agent, job_id, &err);
    g_assert_no_error(err);
    g_assert_nonnull(result);
    g_assert_cmpstr(result, ==, "");

    g_assert_cmpint(wait_terminal(agent, job_id, 5000),
                    ==, LC_SUBAGENT_STATUS_DONE);
}

/* exit_code() on a RUNNING job returns a STATE error, not garbage. */
static void
test_exit_code_while_running(Fixture       *f,
                             gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    gint exit_code = -1;

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 4);
    job_id = lc_subagent_dispatch(agent, "sleep 1", &err);
    g_assert_no_error(err);

    g_assert_false(lc_subagent_exit_code(agent, job_id, &exit_code, &err));
    g_assert_error(err, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_STATE);
}

/* Large stdout (multi-KB) is captured verbatim, no truncation. */
static void
test_large_stdout_capture(Fixture       *f,
                          gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autofree gchar *result = NULL;
    const gchar *cmd =
        "for i in $(seq 1 500); do "
        "  printf 'line%03d-padpadpadpadpadpadpadpadpad\\n' $i; "
        "done; exit 0";

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 4);
    job_id = lc_subagent_dispatch(agent, cmd, &err);
    g_assert_no_error(err);

    g_assert_cmpint(wait_terminal(agent, job_id, 10000),
                    ==, LC_SUBAGENT_STATUS_DONE);
    result = lc_subagent_result(agent, job_id, &err);
    g_assert_no_error(err);
    g_assert_nonnull(result);

    {
        gint lines = 0;
        const gchar *p = result;
        while (*p) { if (*p == '\n') lines++; p++; }
        g_assert_cmpint(lines, ==, 500);
    }
}

/* stderr is captured together with stdout (merged into .out). */
static void
test_stderr_captured(Fixture       *f,
                     gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autofree gchar *result = NULL;

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 4);
    job_id = lc_subagent_dispatch(agent,
        "echo to-stdout; echo to-stderr >&2; exit 0", &err);
    g_assert_no_error(err);
    g_assert_cmpint(wait_terminal(agent, job_id, 5000),
                    ==, LC_SUBAGENT_STATUS_DONE);
    result = lc_subagent_result(agent, job_id, &err);
    g_assert_nonnull(result);
    g_assert_nonnull(g_strstr_len(result, -1, "to-stdout"));
    g_assert_nonnull(g_strstr_len(result, -1, "to-stderr"));
}

/* list() returns an empty array when no jobs exist, not an error. */
static void
test_list_empty(Fixture       *f,
                gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autoptr(GPtrArray) list = NULL;

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 4);
    list = lc_subagent_list(agent, &err);
    g_assert_no_error(err);
    g_assert_nonnull(list);
    g_assert_cmpuint(list->len, ==, 0);
}

/* reap() on empty state_dir succeeds with count=0, doesn't error. */
static void
test_reap_empty_state_dir(Fixture       *f,
                          gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    guint reaped = 999;

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 4);
    g_assert_true(lc_subagent_reap(agent, 0, &reaped, &err));
    g_assert_no_error(err);
    g_assert_cmpuint(reaped, ==, 0);
}

/* Command with shell metachars (quotes, $, backticks) round-trips. */
static void
test_command_with_metachars(Fixture       *f,
                            gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autofree gchar *result = NULL;

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 4);
    job_id = lc_subagent_dispatch(agent,
        "echo $((2+3)); echo 'single quoted'; "
        "printf '%s\\n' \"double quoted\"; exit 0", &err);
    g_assert_no_error(err);
    g_assert_cmpint(wait_terminal(agent, job_id, 5000),
                    ==, LC_SUBAGENT_STATUS_DONE);
    result = lc_subagent_result(agent, job_id, &err);
    g_assert_nonnull(g_strstr_len(result, -1, "5"));
    g_assert_nonnull(g_strstr_len(result, -1, "single quoted"));
    g_assert_nonnull(g_strstr_len(result, -1, "double quoted"));
}

/* Future-dated started_at (clock skew) must not trigger premature reap. */
static void
test_reap_future_timestamp(Fixture       *f,
                           gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autoptr(GPtrArray) list = NULL;
    g_autofree gchar *state_path = NULL;
    g_autofree gchar *forged = NULL;
    gint64 future;
    guint reaped = 0;

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 4);
    job_id = lc_subagent_dispatch(agent,
        "echo skew-test; exit 0", &err);
    g_assert_no_error(err);
    g_assert_cmpint(wait_terminal(agent, job_id, 5000),
                    ==, LC_SUBAGENT_STATUS_DONE);

    /* Forge a started_at one hour in the future to simulate clock skew. */
    state_path = g_strdup_printf("%s/jobs/%s.json",
                                 lc_subagent_get_state_dir(agent),
                                 job_id);
    future = (g_get_real_time() / G_USEC_PER_SEC) + 3600;
    forged = g_strdup_printf(
        "{\"id\":\"%s\",\"pid\":1,\"command\":\"x\",\"started_at\":%"
        G_GINT64_FORMAT "}", job_id, future);
    g_assert_true(g_file_set_contents(state_path, forged, -1, &err));

    /* TTL=60s: with a future started_at the signed-age fix must NOT
     * reap.  (A buggy unsigned subtraction would wrap and reap it.) */
    g_assert_true(lc_subagent_reap(agent, 60, &reaped, &err));
    g_assert_cmpuint(reaped, ==, 0);

    list = lc_subagent_list(agent, &err);
    g_assert_cmpuint(list->len, ==, 1);
}

/* ================================================================= */
/* Prompt routing directive (Since 0.25.0)                            */
/* ================================================================= */

/*
 * The directive exists to stop a model reaching for its own
 * provider-side subagent, whose jobs run outside libreclaw: invisible to
 * the operator, unattributed to the session, never reaped.  So the
 * assertions are about what the text actually tells the model to do, not
 * merely that some text was appended.
 */

static void
test_directive_names_the_tools(void)
{
    const gchar *d = lc_subagent_get_routing_directive();

    g_assert_nonnull(d);

    /* A model that cannot see which tool to call falls back to what it
     * already knows, which is the thing we are trying to prevent. */
    g_assert_nonnull(strstr(d, "subagent_prompt"));
    g_assert_nonnull(strstr(d, "subagent_dispatch"));
    g_assert_nonnull(strstr(d, "subagent_list"));
    g_assert_nonnull(strstr(d, "subagent_status"));
    g_assert_nonnull(strstr(d, "subagent_reap"));

    /* And that it must not use its own. */
    g_assert_nonnull(strstr(d, "MUST"));
    g_assert_nonnull(strstr(d, "Do NOT"));
}

static void
test_augment_disabled_returns_null(void)
{
    g_autoptr(LcSubagent) sa = lc_subagent_new(FALSE, g_get_tmp_dir(), 0);
    g_autofree gchar     *out = NULL;

    /* NULL means "leave the message alone", so a caller never has to
     * check enablement itself -- and a disabled subagent must not spend
     * context on a rule the model cannot act on. */
    out = lc_subagent_augment_prompt(sa, "hello");
    g_assert_null(out);
}

static void
test_augment_enabled_appends(void)
{
    g_autoptr(LcSubagent) sa = lc_subagent_new(TRUE, g_get_tmp_dir(), 0);
    g_autofree gchar     *out = NULL;

    out = lc_subagent_augment_prompt(sa, "please summarise the logs");
    g_assert_nonnull(out);

    /*
     * Appended, never prepended.  Callers parse the head of the body for
     * reply context, mention prefixes and $OVERRIDE directives; a banner
     * in front would hide all three from the parser.
     */
    g_assert_true(g_str_has_prefix(out, "please summarise the logs"));
    g_assert_nonnull(strstr(out, lc_subagent_get_routing_directive()));
    g_assert_true(g_str_has_suffix(out,
                                    lc_subagent_get_routing_directive()));
}

static void
test_augment_preserves_body_exactly(void)
{
    g_autoptr(LcSubagent) sa = lc_subagent_new(TRUE, g_get_tmp_dir(), 0);
    g_autofree gchar     *out = NULL;
    static const gchar   *body =
        "[reply to @zach] $OVERRIDE(model=opus) check \xf0\x9f\xa6\x80 this";

    out = lc_subagent_augment_prompt(sa, body);
    g_assert_nonnull(out);

    /* The original body must survive byte-for-byte at the head: the
     * $OVERRIDE parser and the reply/mention skippers all read from
     * offset zero. */
    g_assert_true(g_str_has_prefix(out, body));
    g_assert_cmpint(out[strlen(body)], ==, '\n');
}

static void
test_augment_empty_body(void)
{
    g_autoptr(LcSubagent) sa = lc_subagent_new(TRUE, g_get_tmp_dir(), 0);
    g_autofree gchar     *from_empty = NULL;
    g_autofree gchar     *from_null = NULL;

    /* No leading blank lines when there is nothing to append to. */
    from_empty = lc_subagent_augment_prompt(sa, "");
    g_assert_cmpstr(from_empty, ==, lc_subagent_get_routing_directive());

    from_null = lc_subagent_augment_prompt(sa, NULL);
    g_assert_cmpstr(from_null, ==, lc_subagent_get_routing_directive());
}

static void
test_augment_is_idempotent_per_call(void)
{
    g_autoptr(LcSubagent) sa = lc_subagent_new(TRUE, g_get_tmp_dir(), 0);
    g_autofree gchar     *once = NULL;
    g_autofree gchar     *twice = NULL;

    /*
     * Called on an already-augmented body it appends again.  That is the
     * documented behaviour rather than a bug -- the caller runs it once
     * per message -- but pinning it means a future "smart" dedup cannot
     * land unnoticed and change what the model sees.
     */
    once  = lc_subagent_augment_prompt(sa, "x");
    twice = lc_subagent_augment_prompt(sa, once);

    g_assert_cmpuint(strlen(twice), >, strlen(once));
}

/* ================================================================= */
/* Prompt jobs (Since 0.25.2)                                         */
/* ================================================================= */

/*
 * The command these build is handed to `bash -c`. So every case below is
 * really one question: can text inside the prompt escape into the shell?
 * A mangled prompt is a bug; an escaped one is arbitrary execution.
 *
 * g_shell_parse_argv() is the oracle -- it splits exactly the way a
 * shell would, so asserting the prompt comes back as ONE argv element,
 * byte-identical, proves nothing leaked out of the quoting.
 */

/* Returns the argv element following @flag, or NULL. */
static gchar *
arg_after(const gchar *command, const gchar *flag)
{
    g_auto(GStrv)     argv = NULL;
    g_autoptr(GError) error = NULL;
    gint              argc = 0, i;

    if (!g_shell_parse_argv(command, &argc, &argv, &error))
        return NULL;

    for (i = 0; i < argc; i++)
        if (g_strcmp0(argv[i], flag) == 0 && i + 1 < argc)
            return g_strdup(argv[i + 1]);

    return NULL;
}

static void
assert_prompt_survives(const gchar *prompt)
{
    g_autofree gchar *cmd =
        lc_subagent_build_prompt_command(prompt, NULL, NULL, NULL, FALSE);
    g_autofree gchar *got = NULL;

    g_assert_nonnull(cmd);
    got = arg_after(cmd, "--prompt");
    /* One argv element, byte-for-byte. If the quoting leaked, the shell
     * would have split it, expanded it, or eaten characters.
     *
     * This is the property that survived the 0.25.9 move from
     * `claude -p` to `libreclaw subagent-run`: rewriting the command
     * string is exactly how quoting gets silently lost. */
    g_assert_cmpstr(got, ==, prompt);
}

static void
test_prompt_command_basic(void)
{
    g_autofree gchar *cmd =
        lc_subagent_build_prompt_command("summarise the logs", NULL,
                                         NULL, NULL, FALSE);
    g_autofree gchar *got = NULL;

    g_assert_nonnull(cmd);

    /* Goes through our own worker, not the claude CLI: that is what
     * gives a prompt job ai.providers, tmux/opencode and accounting. */
    g_assert_nonnull(strstr(cmd, " subagent-run "));
    g_assert_null(strstr(cmd, " -p "));

    got = arg_after(cmd, "--prompt");
    g_assert_cmpstr(got, ==, "summarise the logs");

    /* Absent options are omitted, not passed empty. */
    g_assert_null(strstr(cmd, "--provider"));
    g_assert_null(strstr(cmd, "--usage-file"));
    g_assert_null(strstr(cmd, "--config"));
    g_assert_null(strstr(cmd, "--ephemeral"));
}

static void
test_prompt_command_with_model(void)
{
    g_autofree gchar *cmd =
        lc_subagent_build_prompt_command("hello", "claude-opus-5",
                                         NULL, NULL, FALSE);
    g_autofree gchar *m = NULL;
    g_autofree gchar *p = NULL;

    m = arg_after(cmd, "--provider");
    p = arg_after(cmd, "--prompt");
    g_assert_cmpstr(m, ==, "claude-opus-5");
    g_assert_cmpstr(p, ==, "hello");
}

static void
test_prompt_command_passes_alias_unresolved(void)
{
    g_autofree gchar *cmd = NULL;
    g_autofree gchar *m = NULL;

    /*
     * The alias reaches the worker verbatim.  Resolving it here is what
     * made chat and REST disagree: !subagent pre-resolved through
     * ai.providers and POST /api/v1/subagent did not, so "sonnet" meant
     * two different things depending on how it arrived.
     */
    cmd = lc_subagent_build_prompt_command("hi", "sonnet", NULL, NULL,
                                           FALSE);
    m = arg_after(cmd, "--provider");
    g_assert_cmpstr(m, ==, "sonnet");
}

static void
test_prompt_command_usage_and_config(void)
{
    g_autofree gchar *cmd = NULL;
    g_autofree gchar *u = NULL;
    g_autofree gchar *c = NULL;

    cmd = lc_subagent_build_prompt_command(
        "hi", NULL, "/var/state/jobs/abc.usage.json",
        "/home/someone/.libreclaw/config.yaml", FALSE);

    u = arg_after(cmd, "--usage-file");
    c = arg_after(cmd, "--config");
    g_assert_cmpstr(u, ==, "/var/state/jobs/abc.usage.json");
    g_assert_cmpstr(c, ==, "/home/someone/.libreclaw/config.yaml");
}

static void
test_prompt_command_paths_are_quoted(void)
{
    g_autofree gchar *cmd = NULL;
    g_autofree gchar *u = NULL;
    g_autofree gchar *c = NULL;

    /* A state_dir or config path with a space or a quote in it must not
     * be able to escape the wrapper. */
    cmd = lc_subagent_build_prompt_command(
        "hi", NULL, "/tmp/my jobs/a'b.usage.json",
        "/tmp/conf dir/config.yaml", FALSE);

    u = arg_after(cmd, "--usage-file");
    c = arg_after(cmd, "--config");
    g_assert_cmpstr(u, ==, "/tmp/my jobs/a'b.usage.json");
    g_assert_cmpstr(c, ==, "/tmp/conf dir/config.yaml");
}

static void
test_prompt_command_ephemeral_flag(void)
{
    g_autofree gchar *plain = NULL;
    g_autofree gchar *eph = NULL;

    plain = lc_subagent_build_prompt_command("hi", NULL, NULL, NULL, FALSE);
    eph   = lc_subagent_build_prompt_command("hi", NULL, NULL, NULL, TRUE);

    g_assert_null(strstr(plain, "--ephemeral"));
    g_assert_nonnull(strstr(eph, "--ephemeral"));
}

static void
test_prompt_quoting_apostrophe(void)
{
    /* The single most likely prompt to break a naive implementation --
     * and the reason this function exists at all. */
    assert_prompt_survives("what's broken in the deploy?");
    assert_prompt_survives("don't stop; it isn't done");
}

static void
test_prompt_quoting_command_substitution(void)
{
    /* If any of these reach the shell unquoted the subagent runs them
     * as the user running libreclaw. */
    assert_prompt_survives("check $(whoami) and `id`");
    assert_prompt_survives("cost is $HOME/${PATH}");
    assert_prompt_survives("look at $(rm -rf /tmp/nothing)");
}

static void
test_prompt_quoting_shell_metacharacters(void)
{
    assert_prompt_survives("a; b && c || d");
    assert_prompt_survives("pipe | this > that < other");
    assert_prompt_survives("glob * and ? and [abc]");
    assert_prompt_survives("newline\nin\nthe\nmiddle");
    assert_prompt_survives("tab\there");
    assert_prompt_survives("double \"quotes\" and 'single' mixed");
    assert_prompt_survives("back\\slash and \\\" escaped");
    assert_prompt_survives("trailing backslash \\");
}

static void
test_prompt_quoting_unicode(void)
{
    assert_prompt_survives("summarise \xf0\x9f\xa6\x80 the crab report");
    assert_prompt_survives("caf\xc3\xa9 na\xc3\xafve \xe2\x80\x94 dash");
}

static void
test_prompt_model_is_quoted_too(void)
{
    g_autofree gchar *cmd = NULL;
    g_autofree gchar *m = NULL;

    /* The model can reach here from a chat message, so "it's usually a
     * tame identifier" is not a property to rely on. */
    cmd = lc_subagent_build_prompt_command("hi", "opus; rm -rf /tmp/x",
                                           NULL, NULL, FALSE);
    g_assert_nonnull(cmd);
    m = arg_after(cmd, "--provider");
    g_assert_cmpstr(m, ==, "opus; rm -rf /tmp/x");
}

static void
test_prompt_command_parses_as_one_command(void)
{
    g_autofree gchar *cmd = NULL;
    g_auto(GStrv)     argv = NULL;
    g_autoptr(GError) error = NULL;
    gint              argc = 0;

    /* A prompt full of separators must not turn one command into
     * several. Parsing it yields a single argv with no stray words. */
    cmd = lc_subagent_build_prompt_command(
        "; echo pwned > /tmp/pwned; #", "opus", NULL, NULL, FALSE);
    g_assert_true(g_shell_parse_argv(cmd, &argc, &argv, &error));
    g_assert_no_error(error);

    /* <exe> subagent-run --prompt <prompt> --provider opus */
    g_assert_cmpint(argc, ==, 6);
    g_assert_cmpstr(argv[1], ==, "subagent-run");
    g_assert_cmpstr(argv[3], ==, "; echo pwned > /tmp/pwned; #");
    g_assert_null(strstr(cmd, "> /tmp/pwned\""));
}

static void
test_prompt_command_rejects_empty(void)
{
    /* NULL and "" are programmer errors, not silently-empty prompts. */
    if (g_test_subprocess()) {
        (void)lc_subagent_build_prompt_command("", NULL, NULL, NULL,
                                               FALSE);
        return;
    }
    g_test_trap_subprocess(NULL, 0, 0);
    g_test_trap_assert_failed();
}

static void
test_dispatch_prompt_rejects_empty(void)
{
    g_autoptr(LcSubagent) sa = lc_subagent_new(TRUE, g_get_tmp_dir(), 0);
    g_autoptr(GError)     error = NULL;
    gchar                *id;

    /* The dispatch entry point returns an error rather than asserting,
     * because its input comes from a chat message or REST body. */
    id = lc_subagent_dispatch_prompt(sa, "", NULL, NULL, NULL, NULL, NULL,
                                     NULL, FALSE, &error);
    g_assert_null(id);
    g_assert_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_INVALID_ARG);
    g_clear_error(&error);

    id = lc_subagent_dispatch_prompt(sa, NULL, NULL, NULL, NULL, NULL,
                                     NULL, NULL, FALSE, &error);
    g_assert_null(id);
    g_assert_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_INVALID_ARG);
}

static void
test_dispatch_prompt_disabled(void)
{
    g_autoptr(LcSubagent) sa = lc_subagent_new(FALSE, g_get_tmp_dir(), 0);
    g_autoptr(GError)     error = NULL;
    gchar                *id;

    /* Same gate as a shell dispatch: a prompt job is not a safer subset,
     * because the spawned agent has tool access. */
    id = lc_subagent_dispatch_prompt(sa, "hello", NULL, NULL, NULL, NULL,
                                     NULL, NULL, FALSE, &error);
    g_assert_null(id);
    g_assert_nonnull(error);
}

/*
 * A prompt job must carry the same origin metadata a shell dispatch
 * does, because that metadata is the ONLY thing that gets the result
 * back to the room it was asked for: on_subagent_job_completed() reads
 * origin_channel/room/thread off the job and delivers the report there,
 * and a job with no origin_channel is silently retained for
 * `!subagent result` instead.
 *
 * So this is the test that says "the answer comes back", separately from
 * the fact that a prompt job's *tokens* are not recorded anywhere.
 */
static void
test_dispatch_prompt_records_origin(Fixture       *f,
                                    gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autoptr(LcSubagentJob) job = NULL;

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 0);

    /*
     * Point the worker at /bin/true. Without this the job really runs a
     * model call and bills it on every test run -- which is exactly what
     * happened the first time this test was written.
     */
    g_setenv("LIBRECLAW_SUBAGENT_WORKER", "/bin/true", TRUE);

    job_id = lc_subagent_dispatch_prompt(agent,
                                         "summarise the deploy",
                                         "claude-opus-5",
                                         "deploy summary",
                                         "matrix",
                                         "!room:example.com",
                                         "$thread123",
                                         "matrix:!room:example.com",
                                         FALSE, &err);
    g_assert_no_error(err);
    g_assert_nonnull(job_id);

    job = lc_subagent_get_job(agent, job_id, &err);
    g_assert_no_error(err);
    g_assert_nonnull(job);

    /* Every field the completion handler needs to route the result. */
    g_assert_cmpstr(lc_subagent_job_get_origin_channel(job), ==, "matrix");
    g_assert_cmpstr(lc_subagent_job_get_origin_room(job), ==,
                    "!room:example.com");
    g_assert_cmpstr(lc_subagent_job_get_origin_thread(job), ==,
                    "$thread123");
    g_assert_cmpstr(lc_subagent_job_get_session_key(job), ==,
                    "matrix:!room:example.com");
    g_assert_cmpstr(lc_subagent_job_get_label(job), ==, "deploy summary");

    /* And the recorded command is the quoted prompt, so `!subagent
     * status` shows what was actually asked. */
    g_assert_nonnull(strstr(lc_subagent_job_get_command(job),
                            "summarise the deploy"));
    g_assert_nonnull(strstr(lc_subagent_job_get_command(job),
                            "claude-opus-5"));
}

static void
test_dispatch_prompt_without_origin(Fixture       *f,
                                    gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autoptr(LcSubagentJob) job = NULL;

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 0);

    g_setenv("LIBRECLAW_SUBAGENT_WORKER", "/bin/true", TRUE);

    /* Origin is optional -- a REST caller may not have a room. The job
     * still runs; its result is read back with `!subagent result`. */
    job_id = lc_subagent_dispatch_prompt(agent, "no origin here", NULL,
                                         NULL, NULL, NULL, NULL, NULL,
                                         FALSE, &err);
    g_assert_no_error(err);
    g_assert_nonnull(job_id);

    job = lc_subagent_get_job(agent, job_id, &err);
    g_assert_nonnull(job);
    g_assert_null(lc_subagent_job_get_origin_channel(job));
}

/*
 * A stand-in for `libreclaw subagent-run`: reports the directory it was
 * started in, plus whether the workspace marker is visible from there,
 * and writes a usage sidecar when asked for one.  That is all these
 * tests need, and it never bills a model call.
 *
 * Using /bin/sh directly does NOT work: the command carries flags sh
 * would try to interpret -- which an earlier version of these tests
 * mistook for real output and passed vacuously.  Neither does relying on
 * CLAUDE_CODE_PATH any more: since 0.25.9 the job spawns our worker,
 * which reaches the CLI only after loading config and a provider.
 * Substituting the worker keeps these tests about the *wrapper*
 * (cwd, sentinels, tempdir cleanup), which is what they assert on.
 */
static gchar *
write_fake_worker(Fixture *f)
{
    g_autofree gchar *path = g_build_filename(f->state_dir,
                                              "fake-worker", NULL);
    static const gchar script[] =
        "#!/bin/sh\n"
        "usage=\"\"\n"
        "while [ $# -gt 0 ]; do\n"
        "  case \"$1\" in\n"
        "    --usage-file) usage=\"$2\"; shift 2 ;;\n"
        "    *) shift ;;\n"
        "  esac\n"
        "done\n"
        "pwd\n"
        "if [ -f SOUL.md ]; then cat SOUL.md; fi\n"
        "if [ -n \"$usage\" ]; then\n"
        "  printf '%s' "
        "'{\"model\":\"fake-model\",\"input_tokens\":11,"
        "\"output_tokens\":7}' > \"$usage\"\n"
        "fi\n";

    g_assert_true(g_file_set_contents(path, script, -1, NULL));
    g_assert_cmpint(g_chmod(path, 0700), ==, 0);

    g_setenv("LIBRECLAW_SUBAGENT_WORKER", path, TRUE);
    return g_steal_pointer(&path);
}

/*
 * The bug this replaced: max_concurrent_jobs counted every *.json in the
 * registry, terminal ones included, so N instantly-finished jobs wedged
 * dispatch until the TTL expired -- an hour by default. Reported from
 * Matrix as "every spawn after the first four fails".
 *
 * The flag is named max_CONCURRENT_jobs. A finished job holds no
 * process, no fd and no lock; it must not occupy a slot.
 */
static void
test_cap_counts_running_not_finished(Fixture       *f,
                                     gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *a = NULL, *b = NULL, *c = NULL, *d = NULL;

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 2);
    /* A long TTL, so nothing is reclaimable: this is the exact
     * condition that used to wedge dispatch. */
    lc_subagent_set_job_ttl_seconds(agent, 86400);

    a = lc_subagent_dispatch(agent, "true", &err);
    g_assert_no_error(err);
    b = lc_subagent_dispatch(agent, "true", &err);
    g_assert_no_error(err);

    g_assert_cmpint(wait_terminal(agent, a, 5000), ==,
                    LC_SUBAGENT_STATUS_DONE);
    g_assert_cmpint(wait_terminal(agent, b, 5000), ==,
                    LC_SUBAGENT_STATUS_DONE);

    /* Both finished and neither is reclaimable, yet dispatch must work. */
    c = lc_subagent_dispatch(agent, "true", &err);
    g_assert_no_error(err);
    g_assert_nonnull(c);

    g_assert_cmpint(wait_terminal(agent, c, 5000), ==,
                    LC_SUBAGENT_STATUS_DONE);

    /* And keeps working: the registry now holds 3 jobs against a cap of
     * 2, which is fine because none of them are running. */
    d = lc_subagent_dispatch(agent, "true", &err);
    g_assert_no_error(err);
    g_assert_nonnull(d);

    /* The finished jobs are still readable -- retention is the TTL's
     * job, not the cap's. */
    {
        g_autoptr(LcSubagentJob) job = lc_subagent_get_job(agent, a, &err);
        g_assert_no_error(err);
        g_assert_nonnull(job);
    }
}

static void
test_cap_still_refuses_when_really_busy(Fixture       *f,
                                        gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *a = NULL, *b = NULL;
    gchar *c;

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 2);
    lc_subagent_set_job_ttl_seconds(agent, 86400);

    /* Two genuinely running workers. */
    a = lc_subagent_dispatch(agent, "sleep 30", &err);
    g_assert_no_error(err);
    b = lc_subagent_dispatch(agent, "sleep 30", &err);
    g_assert_no_error(err);

    c = lc_subagent_dispatch(agent, "true", &err);
    g_assert_null(c);
    g_assert_error(err, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_LIMIT);

    /*
     * The message must say what to do. The old one named the flag and
     * left the caller to guess whether waiting would help -- which cost
     * a dozen round trips to characterise from Matrix.
     */
    g_assert_nonnull(strstr(err->message, "already running"));
    g_assert_nonnull(strstr(err->message, "max_concurrent_jobs"));

    lc_subagent_reap(agent, 0, NULL, NULL);
}

/* ---- workspace / ephemeral (Since 0.25.5) ---- */

/*
 * Subagents inherited libreclaw's cwd, which under systemd is the source
 * tree, so a job never saw agent.workspace and none of its bootstrap
 * (identity files, .mcp.json, skills/) applied.
 */
static void
test_job_runs_in_workspace(Fixture       *f,
                           gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autofree gchar *ws = NULL;
    g_autofree gchar *out = NULL;
    g_autofree gchar *marker = NULL;

    (void)user_data;

    ws = g_build_filename(f->state_dir, "fake-workspace", NULL);
    g_assert_cmpint(g_mkdir_with_parents(ws, 0700), ==, 0);

    /* A file only present in the workspace, so `cat` proves the cwd. */
    marker = g_build_filename(ws, "SOUL.md", NULL);
    g_assert_true(g_file_set_contents(marker, "i-am-the-workspace", -1,
                                      NULL));

    agent = lc_subagent_new(TRUE, f->state_dir, 0);
    lc_subagent_set_workspace(agent, ws);
    g_assert_cmpstr(lc_subagent_get_workspace(agent), ==, ws);

    job_id = lc_subagent_dispatch(agent, "cat SOUL.md", &err);
    g_assert_no_error(err);
    g_assert_cmpint(wait_terminal(agent, job_id, 5000), ==,
                    LC_SUBAGENT_STATUS_DONE);

    out = lc_subagent_result(agent, job_id, &err);
    g_assert_no_error(err);
    g_assert_nonnull(strstr(out, "i-am-the-workspace"));
}

static void
test_job_fails_loudly_on_bad_workspace(Fixture       *f,
                                       gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autoptr(LcSubagentJob) job = NULL;

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 0);
    lc_subagent_set_workspace(agent, "/nonexistent/workspace/path");

    /*
     * `cd || exit 1`, not `cd ;`. Silently running in the wrong
     * directory is precisely how the original bug went unnoticed, so a
     * bad workspace must produce a failed job rather than a job that
     * quietly ran somewhere else.
     */
    job_id = lc_subagent_dispatch(agent, "true", &err);
    g_assert_no_error(err);
    g_assert_cmpint(wait_terminal(agent, job_id, 5000), ==,
                    LC_SUBAGENT_STATUS_DONE);

    job = lc_subagent_get_job(agent, job_id, &err);
    g_assert_nonnull(job);
    g_assert_cmpint(lc_subagent_job_get_exit_code(job), ==, 1);
}

static void
test_ephemeral_ignores_workspace(Fixture       *f,
                                 gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autofree gchar *ws = NULL;
    g_autofree gchar *marker = NULL;
    g_autofree gchar *fake = NULL;
    g_autofree gchar *out = NULL;

    (void)user_data;

    fake = write_fake_worker(f);

    ws = g_build_filename(f->state_dir, "ws-ephemeral", NULL);
    g_assert_cmpint(g_mkdir_with_parents(ws, 0700), ==, 0);
    marker = g_build_filename(ws, "SOUL.md", NULL);
    g_assert_true(g_file_set_contents(marker, "WORKSPACE-MARKER", -1, NULL));

    agent = lc_subagent_new(TRUE, f->state_dir, 0);
    lc_subagent_set_workspace(agent, ws);

    job_id = lc_subagent_dispatch_prompt(agent, "do a thing", NULL, NULL,
                                         NULL, NULL, NULL, NULL, TRUE,
                                         &err);
    g_assert_no_error(err);
    g_assert_cmpint(wait_terminal(agent, job_id, 5000), ==,
                    LC_SUBAGENT_STATUS_DONE);

    out = lc_subagent_result(agent, job_id, &err);
    g_assert_no_error(err);
    g_assert_nonnull(out);

    /* Ran somewhere that is not the workspace, and could not see the
     * workspace's bootstrap file -- the whole point of --ephemeral. */
    g_assert_null(strstr(out, "WORKSPACE-MARKER"));
    g_assert_null(strstr(out, "ws-ephemeral"));
}

static void
test_ephemeral_cleans_up_its_tempdir(Fixture       *f,
                                     gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autofree gchar *fake = NULL;
    g_autofree gchar *out = NULL;
    g_auto(GStrv) lines = NULL;

    (void)user_data;

    fake = write_fake_worker(f);
    agent = lc_subagent_new(TRUE, f->state_dir, 0);

    job_id = lc_subagent_dispatch_prompt(agent, "do a thing", NULL, NULL,
                                         NULL, NULL, NULL, NULL, TRUE,
                                         &err);
    g_assert_no_error(err);
    g_assert_cmpint(wait_terminal(agent, job_id, 5000), ==,
                    LC_SUBAGENT_STATUS_DONE);

    out = lc_subagent_result(agent, job_id, &err);
    g_assert_no_error(err);
    lines = g_strsplit(g_strstrip(out), "\n", -1);

    /* First line is the fake CLI's pwd: a real absolute path, and it
     * must be gone. A per-job tempdir that is never removed is a slow
     * disk leak nobody notices until the volume fills. */
    g_assert_nonnull(lines[0]);
    g_assert_true(g_str_has_prefix(lines[0], "/"));
    g_assert_false(g_file_test(lines[0], G_FILE_TEST_EXISTS));
}

static void
test_non_ephemeral_prompt_uses_workspace(Fixture       *f,
                                         gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autofree gchar *ws = NULL;
    g_autofree gchar *marker = NULL;
    g_autofree gchar *fake = NULL;
    g_autofree gchar *out = NULL;

    (void)user_data;

    fake = write_fake_worker(f);

    ws = g_build_filename(f->state_dir, "ws-normal", NULL);
    g_assert_cmpint(g_mkdir_with_parents(ws, 0700), ==, 0);
    marker = g_build_filename(ws, "SOUL.md", NULL);
    g_assert_true(g_file_set_contents(marker, "WORKSPACE-MARKER", -1, NULL));

    agent = lc_subagent_new(TRUE, f->state_dir, 0);
    lc_subagent_set_workspace(agent, ws);

    /* Default is NOT ephemeral: a prompt job runs in agent.workspace and
     * sees its bootstrap, like any other agent. This is the bug that
     * started all of it. */
    job_id = lc_subagent_dispatch_prompt(agent, "do a thing", NULL, NULL,
                                         NULL, NULL, NULL, NULL, FALSE,
                                         &err);
    g_assert_no_error(err);
    g_assert_cmpint(wait_terminal(agent, job_id, 5000), ==,
                    LC_SUBAGENT_STATUS_DONE);

    out = lc_subagent_result(agent, job_id, &err);
    g_assert_no_error(err);
    g_assert_nonnull(strstr(out, "ws-normal"));
    g_assert_nonnull(strstr(out, "WORKSPACE-MARKER"));
}

/* ---- usage accounting (Since 0.25.9) ---- */

/*
 * Prompt jobs used to spend tokens nobody counted: a detached worker
 * reported nothing, so the job never reached token_usage, /api/v1/costs,
 * the budget or the guardian. The worker now leaves a sidecar and the
 * completion sweep reads it.
 */
static void
test_usage_sidecar_round_trip(Fixture       *f,
                              gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autofree gchar *fake = NULL;
    g_autofree gchar *model = NULL;
    gint64 in_tok = 0, out_tok = 0;

    (void)user_data;

    fake  = write_fake_worker(f);
    agent = lc_subagent_new(TRUE, f->state_dir, 0);

    job_id = lc_subagent_dispatch_prompt(agent, "count something", NULL,
                                         NULL, NULL, NULL, NULL, NULL,
                                         TRUE, &err);
    g_assert_no_error(err);
    g_assert_cmpint(wait_terminal(agent, job_id, 5000), ==,
                    LC_SUBAGENT_STATUS_DONE);

    g_assert_true(lc_subagent_read_job_usage(agent, job_id, &model,
                                             &in_tok, &out_tok));
    g_assert_cmpstr(model, ==, "fake-model");
    g_assert_cmpint(in_tok, ==, 11);
    g_assert_cmpint(out_tok, ==, 7);
}

/*
 * The provider rides in the sidecar beside the model (Since 0.30.0) and
 * comes back separately -- and a sidecar from an older worker, which
 * has no provider member, reads back NULL rather than a guess.
 */
static void
test_usage_sidecar_provider(Fixture       *f,
                            gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autofree gchar *path = NULL;

    (void)user_data;

    agent  = lc_subagent_new(TRUE, f->state_dir, 0);
    job_id = lc_subagent_dispatch(agent, "true", &err);
    g_assert_no_error(err);
    g_assert_cmpint(wait_terminal(agent, job_id, 5000), ==,
                    LC_SUBAGENT_STATUS_DONE);
    path = g_strdup_printf("%s/jobs/%s.usage.json", f->state_dir, job_id);

    {
        g_autofree gchar *provider = NULL;
        g_autofree gchar *model = NULL;
        gint64 in_tok = 0, out_tok = 0;

        g_assert_true(g_file_set_contents(path,
            "{\"provider\":\"opencode\",\"model\":\"glm-5\","
            "\"input_tokens\":3,\"output_tokens\":4}", -1, NULL));
        g_assert_true(lc_subagent_read_job_usage_full(agent, job_id,
                                                      &provider, &model,
                                                      &in_tok, &out_tok));
        g_assert_cmpstr(provider, ==, "opencode");
        g_assert_cmpstr(model, ==, "glm-5");
        g_assert_cmpint(in_tok, ==, 3);
        g_assert_cmpint(out_tok, ==, 4);
    }

    {
        g_autofree gchar *provider = NULL;
        g_autofree gchar *model = NULL;
        gint64 in_tok = 0, out_tok = 0;

        g_assert_true(g_file_set_contents(path,
            "{\"model\":\"old\",\"input_tokens\":1,"
            "\"output_tokens\":2}", -1, NULL));
        g_assert_true(lc_subagent_read_job_usage_full(agent, job_id,
                                                      &provider, &model,
                                                      &in_tok, &out_tok));
        g_assert_null(provider);
        g_assert_cmpstr(model, ==, "old");
    }
}

static void
test_usage_absent_for_shell_dispatch(Fixture       *f,
                                     gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autofree gchar *model = NULL;
    gint64 in_tok = -1, out_tok = -1;

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 0);

    /* A shell dispatch runs a command, not a model. No sidecar, and
     * that is not a failure -- it must simply bill nothing. */
    job_id = lc_subagent_dispatch(agent, "true", &err);
    g_assert_no_error(err);
    g_assert_cmpint(wait_terminal(agent, job_id, 5000), ==,
                    LC_SUBAGENT_STATUS_DONE);

    g_assert_false(lc_subagent_read_job_usage(agent, job_id, &model,
                                              &in_tok, &out_tok));
    g_assert_null(model);
    g_assert_cmpint(in_tok, ==, 0);
    g_assert_cmpint(out_tok, ==, 0);
}

/*
 * Every way a sidecar can be unusable. None may look like job failure:
 * the job did the work, only the accounting is missing.
 */
static void
test_usage_malformed_is_not_failure(Fixture       *f,
                                    gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autofree gchar *path = NULL;
    gsize i;
    static const gchar *bad[] = {
        "",                                   /* empty */
        "{\"model\":\"m\",\"input_tokens\":", /* truncated */
        "not json at all",
        "[1,2,3]",                            /* right syntax, wrong shape */
        "{\"model\":\"m\"}",                  /* no token members */
        "null"
    };

    (void)user_data;

    agent  = lc_subagent_new(TRUE, f->state_dir, 0);
    job_id = lc_subagent_dispatch(agent, "true", &err);
    g_assert_no_error(err);
    g_assert_cmpint(wait_terminal(agent, job_id, 5000), ==,
                    LC_SUBAGENT_STATUS_DONE);

    path = g_strdup_printf("%s/jobs/%s.usage.json", f->state_dir, job_id);

    for (i = 0; i < G_N_ELEMENTS(bad); i++) {
        g_autofree gchar *model = NULL;
        gint64 in_tok = -1, out_tok = -1;

        g_assert_true(g_file_set_contents(path, bad[i], -1, NULL));

        g_assert_false(lc_subagent_read_job_usage(agent, job_id, &model,
                                                  &in_tok, &out_tok));
        g_assert_cmpint(in_tok, ==, 0);
        g_assert_cmpint(out_tok, ==, 0);

        /* And the job itself is still fine. */
        g_assert_cmpint(wait_terminal(agent, job_id, 1000), ==,
                        LC_SUBAGENT_STATUS_DONE);
    }
}

static void
test_usage_sidecar_is_reaped(Fixture       *f,
                             gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autofree gchar *fake = NULL;
    g_autofree gchar *path = NULL;
    guint reaped = 0;

    (void)user_data;

    fake  = write_fake_worker(f);
    agent = lc_subagent_new(TRUE, f->state_dir, 0);

    job_id = lc_subagent_dispatch_prompt(agent, "x", NULL, NULL, NULL,
                                         NULL, NULL, NULL, TRUE, &err);
    g_assert_no_error(err);
    g_assert_cmpint(wait_terminal(agent, job_id, 5000), ==,
                    LC_SUBAGENT_STATUS_DONE);

    path = g_strdup_printf("%s/jobs/%s.usage.json", f->state_dir, job_id);
    g_assert_true(g_file_test(path, G_FILE_TEST_EXISTS));

    /* A sidecar left behind after its job is gone is a slow disk leak
     * of exactly the kind the .out/.done files were already careful
     * about. */
    g_assert_true(lc_subagent_reap(agent, 0, &reaped, &err));
    g_assert_no_error(err);
    g_assert_cmpuint(reaped, ==, 1);
    g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
}

/*
 * The worker resolves ai.providers in its own process, so it has to be
 * told which config the daemon was started from. Letting it re-derive
 * the default path would work until someone ran the daemon with -c
 * pointing elsewhere, and then a job would silently resolve its provider
 * against a different file than the session that asked for it.
 */
static void
test_config_path_reaches_the_worker(Fixture       *f,
                                    gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *config_path = NULL;
    g_autofree gchar *state_dir = NULL;
    g_autofree gchar *job_id = NULL;
    g_autoptr(LcSubagentJob) job = NULL;
    g_autofree gchar *yaml = NULL;

    (void)user_data;

    state_dir   = g_build_filename(f->state_dir, "state", NULL);
    config_path = g_build_filename(f->state_dir, "custom.yaml", NULL);
    yaml = g_strdup_printf(
        "agent:\n"
        "  name: \"t\"\n"
        "  workspace: \"%s\"\n"
        "ai:\n"
        "  subagent:\n"
        "    enabled: true\n"
        "    state_dir: \"%s\"\n",
        f->state_dir, state_dir);
    g_assert_true(g_file_set_contents(config_path, yaml, -1, NULL));

    config = lc_config_new();
    g_assert_true(lc_config_load_from_path(config, config_path, &err));
    g_assert_no_error(err);

    agent = lc_subagent_new_from_config(config);
    g_assert_true(lc_subagent_is_enabled(agent));

    g_setenv("LIBRECLAW_SUBAGENT_WORKER", "/bin/true", TRUE);
    job_id = lc_subagent_dispatch_prompt(agent, "hi", NULL, NULL, NULL,
                                         NULL, NULL, NULL, TRUE, &err);
    g_assert_no_error(err);

    job = lc_subagent_get_job(agent, job_id, &err);
    g_assert_nonnull(job);
    g_assert_nonnull(strstr(lc_subagent_job_get_command(job),
                            config_path));
    g_unsetenv("LIBRECLAW_SUBAGENT_WORKER");
}

/* ---- retention (Since 0.25.9) ---- */

/*
 * The bug: reap measured age from started_at, so any job that ran longer
 * than the TTL was deleted the instant it finished -- its output gone
 * before anyone could read it, which is the opposite of what a retention
 * window is for.
 *
 * Simulated by backdating started_at well past the TTL while the job
 * finishes now. Under the old rule this is reaped; under the new one it
 * is fresh, because it just finished.
 */
static void
test_reap_measures_from_finish_not_start(Fixture       *f,
                                         gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autofree gchar *state_path = NULL;
    g_autofree gchar *out = NULL;
    g_autofree gchar *contents = NULL;
    g_autofree gchar *patched = NULL;
    guint reaped = 0;

    (void)user_data;

    agent  = lc_subagent_new(TRUE, f->state_dir, 0);
    job_id = lc_subagent_dispatch(agent, "echo keep-me", &err);
    g_assert_no_error(err);
    g_assert_cmpint(wait_terminal(agent, job_id, 5000), ==,
                    LC_SUBAGENT_STATUS_DONE);

    /* Pretend it started two hours ago and ran until just now. */
    state_path = g_strdup_printf("%s/jobs/%s.json", f->state_dir, job_id);
    g_assert_true(g_file_get_contents(state_path, &contents, NULL, NULL));
    {
        g_autofree gchar *needle = NULL;
        gchar *at = NULL;

        needle = g_strdup("\"started_at\":");
        at = strstr(contents, needle);
        g_assert_nonnull(at);
        *at = '\0';
        patched = g_strdup_printf(
            "%s\"started_at\":%" G_GINT64_FORMAT ",\"_\":0}",
            contents,
            (gint64)(g_get_real_time() / G_USEC_PER_SEC) - 7200);
    }
    g_assert_true(g_file_set_contents(state_path, patched, -1, NULL));

    g_assert_true(lc_subagent_reap(agent, 3600, &reaped, &err));
    g_assert_no_error(err);
    g_assert_cmpuint(reaped, ==, 0);

    /* And the output is still readable, which is the point. */
    out = lc_subagent_result(agent, job_id, &err);
    g_assert_no_error(err);
    g_assert_nonnull(strstr(out, "keep-me"));
}

/*
 * job_ttl_seconds: 0 used to be handed straight to the reap primitive,
 * where 0 is the force-everything sentinel -- so the knob meant for
 * "keep jobs longer" silently deleted every job the moment it finished.
 */
static void
test_config_ttl_zero_never_reaps(Fixture       *f,
                                 gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    guint reaped = 99;

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 0);
    lc_subagent_set_job_ttl_seconds(agent, 0);

    job_id = lc_subagent_dispatch(agent, "true", &err);
    g_assert_no_error(err);
    g_assert_cmpint(wait_terminal(agent, job_id, 5000), ==,
                    LC_SUBAGENT_STATUS_DONE);

    g_assert_true(lc_subagent_reap_expired(agent, &reaped, &err));
    g_assert_no_error(err);
    g_assert_cmpuint(reaped, ==, 0);

    /* Still there. */
    g_assert_cmpint(wait_terminal(agent, job_id, 1000), ==,
                    LC_SUBAGENT_STATUS_DONE);
}

/*
 * The same 0 keeps meaning force-everything when an operator types it.
 * That is a person choosing, not a default misfiring, and the two must
 * not collapse into one behaviour.
 */
static void
test_explicit_reap_zero_still_forces(Fixture       *f,
                                     gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    guint reaped = 0;

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 0);
    lc_subagent_set_job_ttl_seconds(agent, 0);

    job_id = lc_subagent_dispatch(agent, "true", &err);
    g_assert_no_error(err);
    g_assert_cmpint(wait_terminal(agent, job_id, 5000), ==,
                    LC_SUBAGENT_STATUS_DONE);

    g_assert_true(lc_subagent_reap(agent, 0, &reaped, &err));
    g_assert_no_error(err);
    g_assert_cmpuint(reaped, ==, 1);
}

/*
 * State files written before 0.25.9 have no finished_at of any kind, and
 * a job killed outright never writes a .done sentinel. Neither may be
 * skipped, treated as age zero, or become immortal.
 */
static void
test_reap_falls_back_when_no_sentinel(Fixture       *f,
                                      gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autofree gchar *state_path = NULL;
    g_autofree gchar *done_path = NULL;
    g_autofree gchar *out_path = NULL;
    g_autofree gchar *contents = NULL;
    g_autofree gchar *patched = NULL;
    guint reaped = 0;

    (void)user_data;

    /*
     * The .done file is removed and status then comes from
     * pid_is_alive().  The worker was reparented to PID 1; when that
     * is sleep it never reaps, the zombie still answers kill(pid, 0),
     * and reap treats the job as RUNNING.  Container-init, VENTURE #20,
     * not a retention regression.
     */
    if (!pid1_reaps()) {
        g_test_skip("PID 1 is sleep and does not reap zombies "
                    "(clawtilla container-init, VENTURE #20)");
        return;
    }

    agent  = lc_subagent_new(TRUE, f->state_dir, 0);
    job_id = lc_subagent_dispatch(agent, "true", &err);
    g_assert_no_error(err);
    g_assert_cmpint(wait_terminal(agent, job_id, 5000), ==,
                    LC_SUBAGENT_STATUS_DONE);

    state_path = g_strdup_printf("%s/jobs/%s.json", f->state_dir, job_id);
    done_path  = g_strdup_printf("%s/jobs/%s.done", f->state_dir, job_id);
    out_path   = g_strdup_printf("%s/jobs/%s.out", f->state_dir, job_id);

    /* A job killed outright leaves neither file, so started_at is the
     * only timestamp there is.  Backdate it well past the TTL. */
    g_assert_cmpint(g_unlink(done_path), ==, 0);
    g_assert_cmpint(g_unlink(out_path), ==, 0);

    /*
     * The sentinel is written just before the worker shell exits, so
     * the worker can still be alive here -- reported RUNNING, and never
     * reaped.  Under load that lost the race (0 reaped).  Wait for it.
     */
    g_assert_cmpint(wait_terminal(agent, job_id, 5000), ==,
                    LC_SUBAGENT_STATUS_DEAD);

    g_assert_true(g_file_get_contents(state_path, &contents, NULL, NULL));
    {
        gchar *at = strstr(contents, "\"started_at\":");

        g_assert_nonnull(at);
        *at = '\0';
        patched = g_strdup_printf(
            "%s\"started_at\":%" G_GINT64_FORMAT ",\"_\":0}",
            contents,
            (gint64)(g_get_real_time() / G_USEC_PER_SEC) - 7200);
    }
    g_assert_true(g_file_set_contents(state_path, patched, -1, NULL));

    /* Fresh under a long TTL: the fallback must still produce a real
     * age, not treat a missing sentinel as age zero or as immortal. */
    g_assert_true(lc_subagent_reap(agent, 86400, &reaped, &err));
    g_assert_no_error(err);
    g_assert_cmpuint(reaped, ==, 0);

    /* Two hours old under a one-hour TTL: reaped. */
    g_assert_true(lc_subagent_reap(agent, 3600, &reaped, &err));
    g_assert_no_error(err);
    g_assert_cmpuint(reaped, ==, 1);
    g_assert_false(g_file_test(state_path, G_FILE_TEST_EXISTS));
}

/* ---- report rendering (Since 0.25.5) ---- */

/*
 * The report is markdown with a fenced code block. Delivery used to pass
 * NULL for html_body, and Matrix only emits formatted_body when an HTML
 * body is supplied -- so readers saw literal ``` and no code block.
 * These use real dispatched jobs, so the shape asserted is the shape
 * that actually reaches a room.
 */

static gint
count_fences(const gchar *s)
{
    gint n = 0;

    while ((s = strstr(s, "```")) != NULL) { n++; s += 3; }
    return n;
}

static void
test_report_does_not_fence_output(Fixture       *f,
                                  gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autoptr(LcSubagentJob) job = NULL;
    g_autofree gchar *out = NULL;
    g_autofree gchar *report = NULL;

    (void)user_data;

    agent  = lc_subagent_new(TRUE, f->state_dir, 0);
    job_id = lc_subagent_dispatch(agent, "printf 'line one\\nline two\\n'",
                                  &err);
    g_assert_no_error(err);
    g_assert_cmpint(wait_terminal(agent, job_id, 5000), ==,
                    LC_SUBAGENT_STATUS_DONE);

    job    = lc_subagent_get_job(agent, job_id, &err);
    out    = lc_subagent_result(agent, job_id, &err);
    report = lc_app_subagent_report_text(job, out);

    g_assert_nonnull(strstr(report, "line one"));
    /* No wrapper fence: see the inversion test below for why. */
    g_assert_cmpint(count_fences(report), ==, 0);
}

/*
 * The bug this replaced. A prompt job's output is markdown and usually
 * contains its own fenced block. Wrapping the report in ``` meant the
 * job's opening fence CLOSED the wrapper: everything after it rendered
 * as prose, and the prose before it rendered as code. Inverted, and
 * unreadable.
 */
static void
test_report_survives_markdown_output(Fixture       *f,
                                     gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autoptr(LcSubagentJob) job = NULL;
    g_autofree gchar *out = NULL;
    g_autofree gchar *report = NULL;
    g_autofree gchar *html = NULL;

    (void)user_data;

    agent  = lc_subagent_new(TRUE, f->state_dir, 0);
    /*
     * Output that is itself markdown, with its own fenced code block.
     *
     * An explicit label matters here: the report falls back to the
     * COMMAND when no label is given, and this command contains
     * backticks, which would confound what the fences in the rendered
     * report came from.
     */
    job_id = lc_subagent_dispatch_full(
        agent,
        "printf '## Findings\\n\\nHere is the fix:\\n\\n"
        "```c\\nint main(void) { return 0; }\\n```\\n\\nDone.\\n'",
        "markdown job", NULL, NULL, NULL, NULL,
        &err);
    g_assert_no_error(err);
    g_assert_cmpint(wait_terminal(agent, job_id, 5000), ==,
                    LC_SUBAGENT_STATUS_DONE);

    job    = lc_subagent_get_job(agent, job_id, &err);
    out    = lc_subagent_result(agent, job_id, &err);
    report = lc_app_subagent_report_text(job, out);
    html   = cmark_markdown_to_html(report, strlen(report),
                                    CMARK_OPT_DEFAULT);

    /* The job's OWN code block renders as a code block ... */
    g_assert_nonnull(strstr(html, "<code"));
    g_assert_nonnull(strstr(html, "int main(void)"));
    /* ... its heading renders as a heading ... */
    g_assert_nonnull(strstr(html, "<h2>Findings</h2>"));
    /* ... and the prose around it stays prose, which is exactly what
     * the wrapper fence used to invert. */
    g_assert_nonnull(strstr(html, "<p>Done.</p>"));
    /* No stray literal backticks left in the rendered output. */
    g_assert_null(strstr(html, "```"));
}

static void
test_report_output_cannot_inject_html(Fixture       *f,
                                      gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autoptr(LcSubagentJob) job = NULL;
    g_autofree gchar *out = NULL;
    g_autofree gchar *report = NULL;
    g_autofree gchar *html = NULL;

    (void)user_data;

    agent  = lc_subagent_new(TRUE, f->state_dir, 0);
    /*
     * Without the fence the output is no longer escaped wholesale, so
     * this is the case that matters: job output is arbitrary -- it can
     * include fetched web content -- and must not become live markup in
     * the room.
     */
    job_id = lc_subagent_dispatch(agent,
                                  "printf '<script>alert(1)</script>\\n'",
                                  &err);
    g_assert_no_error(err);
    g_assert_cmpint(wait_terminal(agent, job_id, 5000), ==,
                    LC_SUBAGENT_STATUS_DONE);

    job    = lc_subagent_get_job(agent, job_id, &err);
    out    = lc_subagent_result(agent, job_id, &err);
    report = lc_app_subagent_report_text(job, out);
    html   = cmark_markdown_to_html(report, strlen(report),
                                    CMARK_OPT_DEFAULT);

    g_assert_null(strstr(html, "<script>"));
}

static void
test_report_no_output(Fixture       *f,
                      gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autoptr(LcSubagentJob) job = NULL;
    g_autofree gchar *report = NULL;

    (void)user_data;

    agent  = lc_subagent_new(TRUE, f->state_dir, 0);
    job_id = lc_subagent_dispatch(agent, "true", &err);
    g_assert_no_error(err);
    g_assert_cmpint(wait_terminal(agent, job_id, 5000), ==,
                    LC_SUBAGENT_STATUS_DONE);

    job    = lc_subagent_get_job(agent, job_id, &err);
    report = lc_app_subagent_report_text(job, "");

    g_assert_nonnull(strstr(report, "(no output)"));
    g_assert_cmpint(count_fences(report), ==, 0);
}

static void
test_report_truncation_keeps_the_tail(Fixture       *f,
                                      gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autoptr(LcSubagentJob) job = NULL;
    g_autofree gchar *report = NULL;
    g_autofree gchar *big = NULL;
    GString *b = g_string_new(NULL);
    gint i;

    (void)user_data;

    for (i = 0; i < 20000; i++)
        g_string_append_printf(b, "line %d\n", i);
    g_string_append(b, "THE-ERROR-IS-HERE\n");
    big = g_string_free(b, FALSE);

    agent  = lc_subagent_new(TRUE, f->state_dir, 0);
    job_id = lc_subagent_dispatch(agent, "true", &err);
    g_assert_cmpint(wait_terminal(agent, job_id, 5000), ==,
                    LC_SUBAGENT_STATUS_DONE);
    job    = lc_subagent_get_job(agent, job_id, &err);

    report = lc_app_subagent_report_text(job, big);

    /* A failing job's error is at the end, so truncation drops the
     * front. Keeping the head would throw away the useful part. */
    g_assert_nonnull(strstr(report, "THE-ERROR-IS-HERE"));
    g_assert_nonnull(strstr(report, "omitted"));
    g_assert_null(strstr(report, "line 0\n"));
    g_assert_cmpint(count_fences(report), ==, 0);
}

/*
 * The cut lands between characters: a report that began in the middle of
 * one was no UTF-8, and nothing after it could carry it as JSON.
 */
static void
test_report_truncation_is_whole_characters(Fixture       *f,
                                           gconstpointer  user_data)
{
    g_autoptr(LcSubagent) agent = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *job_id = NULL;
    g_autoptr(LcSubagentJob) job = NULL;
    gint pad;

    (void)user_data;

    agent  = lc_subagent_new(TRUE, f->state_dir, 0);
    job_id = lc_subagent_dispatch(agent, "true", &err);
    g_assert_cmpint(wait_terminal(agent, job_id, 5000), ==,
                    LC_SUBAGENT_STATUS_DONE);
    job    = lc_subagent_get_job(agent, job_id, &err);

    /* Three lengths, so that at most one cut is right by luck. */
    for (pad = 0; pad < 3; pad++) {
        g_autoptr(GString) big = g_string_new(NULL);
        g_autofree gchar *report = NULL;
        gint i;

        for (i = 0; i < 100000; i++)
            g_string_append(big, "\xe6\xbc\xa2");
        for (i = 0; i < pad; i++)
            g_string_append_c(big, 'z');

        report = lc_app_subagent_report_text(job, big->str);
        g_assert_nonnull(strstr(report, "omitted"));
        g_assert_true(g_utf8_validate(report, -1, NULL));
    }
}

/*
 * The wrapper records the exit code whatever the command is.  One ending
 * in a comment took the closing bracket and the exit-code file with it,
 * a here-document never found its end, and one the shell cannot read
 * failed before the wrapper ran: each was reported dead, output and all.
 */
static void
test_command_cannot_swallow_the_wrapper(Fixture       *f,
                                        gconstpointer  user_data)
{
    static const struct {
        const gchar *command;
        const gchar *output;    /* NULL: a command that cannot be read */
    } cases[] = {
        { "echo one # and a note",         "one" },
        { "cat <<END\ntwo\nEND",           "two" },
        { "echo three \\",                 "three" },
        { "echo 'it''s' \"$((2 + 2))\"",   "its 4" },
        { "echo 'never closed",            NULL }
    };
    g_autoptr(LcSubagent) agent = NULL;
    guint i;

    (void)user_data;

    agent = lc_subagent_new(TRUE, f->state_dir, 0);
    for (i = 0; i < G_N_ELEMENTS(cases); i++) {
        g_autoptr(GError) err = NULL;
        g_autofree gchar *job_id = NULL;
        g_autofree gchar *out = NULL;
        gint code = -1;

        job_id = lc_subagent_dispatch(agent, cases[i].command, &err);
        g_assert_no_error(err);
        g_assert_cmpint(wait_terminal(agent, job_id, 5000), ==,
                        LC_SUBAGENT_STATUS_DONE);
        out = lc_subagent_result(agent, job_id, &err);
        g_assert_no_error(err);
        g_assert_true(lc_subagent_exit_code(agent, job_id, &code, &err));
        g_assert_no_error(err);
        if (cases[i].output != NULL) {
            g_assert_cmpint(code, ==, 0);
            g_assert_nonnull(strstr(out, cases[i].output));
        } else {
            g_assert_cmpint(code, !=, 0);
        }
    }
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add("/subagent/command-cannot-swallow-the-wrapper", Fixture, NULL,
               fixture_setup, test_command_cannot_swallow_the_wrapper,
               fixture_teardown);
    g_test_add("/subagent/report-truncation-whole-characters", Fixture, NULL,
               fixture_setup, test_report_truncation_is_whole_characters,
               fixture_teardown);

    g_test_add("/subagent/opt-in-gate", Fixture, NULL,
               fixture_setup, test_opt_in_gate, fixture_teardown);
    g_test_add("/subagent/dispatch-and-done", Fixture, NULL,
               fixture_setup, test_dispatch_and_done, fixture_teardown);
    g_test_add("/subagent/exit-code-nonzero", Fixture, NULL,
               fixture_setup, test_exit_code_nonzero, fixture_teardown);
    g_test_add("/subagent/status-running-long-job", Fixture, NULL,
               fixture_setup, test_status_running_long_job,
               fixture_teardown);
    g_test_add("/subagent/status-not-found", Fixture, NULL,
               fixture_setup, test_status_not_found, fixture_teardown);
    g_test_add("/subagent/rejects-malformed-job-id", Fixture, NULL,
               fixture_setup, test_rejects_malformed_job_id,
               fixture_teardown);
    g_test_add("/subagent/list-returns-all-ids", Fixture, NULL,
               fixture_setup, test_list_returns_all_ids, fixture_teardown);
    g_test_add("/subagent/reap-terminal-jobs", Fixture, NULL,
               fixture_setup, test_reap_terminal_jobs, fixture_teardown);
    g_test_add("/subagent/reap-respects-ttl", Fixture, NULL,
               fixture_setup, test_reap_respects_ttl, fixture_teardown);
    g_test_add("/subagent/max-concurrent-jobs", Fixture, NULL,
               fixture_setup, test_max_concurrent_jobs, fixture_teardown);
    g_test_add("/subagent/finished-prompt-jobs-free-the-limit", Fixture, NULL,
               fixture_setup, test_finished_prompt_jobs_free_the_limit, fixture_teardown);
    g_test_add("/subagent/dispatch-rejects-empty-command", Fixture, NULL,
               fixture_setup, test_dispatch_rejects_empty_command,
               fixture_teardown);
    g_test_add("/subagent/cross-process-persistence", Fixture, NULL,
               fixture_setup, test_cross_process_persistence,
               fixture_teardown);
    g_test_add("/subagent/dead-when-pid-vanishes", Fixture, NULL,
               fixture_setup, test_dead_when_pid_vanishes, fixture_teardown);
    g_test_add_func("/subagent/status-to-string", test_status_to_string);
    g_test_add("/subagent/done-file-is-not-followed", Fixture, NULL,
               fixture_setup, test_done_file_is_not_followed,
               fixture_teardown);
    g_test_add("/subagent/quote-in-state-dir", Fixture, NULL,
               fixture_setup, test_quote_in_state_dir, fixture_teardown);
    g_test_add("/subagent/result-while-running", Fixture, NULL,
               fixture_setup, test_result_while_running, fixture_teardown);
    g_test_add("/subagent/exit-code-while-running", Fixture, NULL,
               fixture_setup, test_exit_code_while_running,
               fixture_teardown);
    g_test_add("/subagent/large-stdout-capture", Fixture, NULL,
               fixture_setup, test_large_stdout_capture, fixture_teardown);
    g_test_add("/subagent/stderr-captured", Fixture, NULL,
               fixture_setup, test_stderr_captured, fixture_teardown);
    g_test_add("/subagent/list-empty", Fixture, NULL,
               fixture_setup, test_list_empty, fixture_teardown);
    g_test_add("/subagent/reap-empty-state-dir", Fixture, NULL,
               fixture_setup, test_reap_empty_state_dir, fixture_teardown);
    g_test_add("/subagent/command-with-metachars", Fixture, NULL,
               fixture_setup, test_command_with_metachars, fixture_teardown);
    g_test_add("/subagent/reap-future-timestamp", Fixture, NULL,
               fixture_setup, test_reap_future_timestamp, fixture_teardown);

    /* 0.24.0: routing metadata, job descriptors, completion watch. */
    g_test_add("/subagent/dispatch-full-records-origin", Fixture, NULL,
               fixture_setup, test_dispatch_full_records_origin,
               fixture_teardown);
    g_test_add("/subagent/prompt-records-origin", Fixture, NULL,
               fixture_setup, test_dispatch_prompt_records_origin,
               fixture_teardown);
    g_test_add("/subagent/prompt-without-origin", Fixture, NULL,
               fixture_setup, test_dispatch_prompt_without_origin,
               fixture_teardown);
    g_test_add("/subagent/get-job-without-metadata", Fixture, NULL,
               fixture_setup, test_get_job_without_metadata,
               fixture_teardown);
    g_test_add("/subagent/list-jobs-returns-descriptors", Fixture, NULL,
               fixture_setup, test_list_jobs_returns_descriptors,
               fixture_teardown);
    g_test_add("/subagent/job-copy-is-deep", Fixture, NULL,
               fixture_setup, test_job_copy_is_deep, fixture_teardown);
    g_test_add("/subagent/job-free-null", Fixture, NULL,
               fixture_setup, test_job_free_null, fixture_teardown);
    g_test_add("/subagent/dispatch-reclaims-at-cap", Fixture, NULL,
               fixture_setup, test_dispatch_reclaims_at_cap,
               fixture_teardown);
    g_test_add("/subagent/legacy-state-file-readable", Fixture, NULL,
               fixture_setup, test_legacy_state_file_readable,
               fixture_teardown);
    g_test_add("/subagent/reused-pid-is-not-running", Fixture, NULL,
               fixture_setup, test_reused_pid_is_not_running,
               fixture_teardown);
    g_test_add("/subagent/ttl-accessors", Fixture, NULL,
               fixture_setup, test_ttl_accessors, fixture_teardown);
    g_test_add("/subagent/announced-once-across-restarts", Fixture, NULL,
               fixture_setup, test_announced_once_across_restarts,
               fixture_teardown);

    /* 0.25.9: usage accounting and retention. */
    g_test_add("/subagent/usage/round-trip", Fixture, NULL,
               fixture_setup, test_usage_sidecar_round_trip,
               fixture_teardown);
    g_test_add("/subagent/usage/provider", Fixture, NULL,
               fixture_setup, test_usage_sidecar_provider,
               fixture_teardown);
    g_test_add("/subagent/usage/absent-for-shell", Fixture, NULL,
               fixture_setup, test_usage_absent_for_shell_dispatch,
               fixture_teardown);
    g_test_add("/subagent/usage/malformed-is-not-failure", Fixture, NULL,
               fixture_setup, test_usage_malformed_is_not_failure,
               fixture_teardown);
    g_test_add("/subagent/usage/sidecar-reaped", Fixture, NULL,
               fixture_setup, test_usage_sidecar_is_reaped,
               fixture_teardown);
    g_test_add("/subagent/config-path-reaches-worker", Fixture, NULL,
               fixture_setup, test_config_path_reaches_the_worker,
               fixture_teardown);
    g_test_add("/subagent/retention/from-finish-not-start", Fixture, NULL,
               fixture_setup, test_reap_measures_from_finish_not_start,
               fixture_teardown);
    g_test_add("/subagent/retention/config-zero-never-reaps", Fixture, NULL,
               fixture_setup, test_config_ttl_zero_never_reaps,
               fixture_teardown);
    g_test_add("/subagent/retention/explicit-zero-forces", Fixture, NULL,
               fixture_setup, test_explicit_reap_zero_still_forces,
               fixture_teardown);
    g_test_add("/subagent/retention/fallback-no-sentinel", Fixture, NULL,
               fixture_setup, test_reap_falls_back_when_no_sentinel,
               fixture_teardown);

    g_test_add_func("/lc/subagent/directive/names-tools",
                    test_directive_names_the_tools);
    g_test_add_func("/lc/subagent/augment/disabled",
                    test_augment_disabled_returns_null);
    g_test_add_func("/lc/subagent/augment/appends",
                    test_augment_enabled_appends);
    g_test_add_func("/lc/subagent/augment/preserves-body",
                    test_augment_preserves_body_exactly);
    g_test_add_func("/lc/subagent/augment/empty-body",
                    test_augment_empty_body);
    g_test_add_func("/lc/subagent/augment/repeat-appends",
                    test_augment_is_idempotent_per_call);

    g_test_add_func("/lc/subagent/prompt/basic", test_prompt_command_basic);
    g_test_add_func("/lc/subagent/prompt/alias-unresolved",
                    test_prompt_command_passes_alias_unresolved);
    g_test_add_func("/lc/subagent/prompt/usage-and-config",
                    test_prompt_command_usage_and_config);
    g_test_add_func("/lc/subagent/prompt/paths-quoted",
                    test_prompt_command_paths_are_quoted);
    g_test_add_func("/lc/subagent/prompt/ephemeral-flag",
                    test_prompt_command_ephemeral_flag);
    g_test_add_func("/lc/subagent/prompt/with-model",
                    test_prompt_command_with_model);
    g_test_add_func("/lc/subagent/prompt/quote-apostrophe",
                    test_prompt_quoting_apostrophe);
    g_test_add_func("/lc/subagent/prompt/quote-substitution",
                    test_prompt_quoting_command_substitution);
    g_test_add_func("/lc/subagent/prompt/quote-metachars",
                    test_prompt_quoting_shell_metacharacters);
    g_test_add_func("/lc/subagent/prompt/quote-unicode",
                    test_prompt_quoting_unicode);
    g_test_add_func("/lc/subagent/prompt/model-quoted",
                    test_prompt_model_is_quoted_too);
    g_test_add_func("/lc/subagent/prompt/single-command",
                    test_prompt_command_parses_as_one_command);
    g_test_add_func("/lc/subagent/prompt/rejects-empty",
                    test_prompt_command_rejects_empty);
    g_test_add_func("/lc/subagent/prompt/dispatch-rejects-empty",
                    test_dispatch_prompt_rejects_empty);
    g_test_add_func("/lc/subagent/prompt/dispatch-disabled",
                    test_dispatch_prompt_disabled);

    g_test_add("/subagent/cap-counts-running", Fixture, NULL,
               fixture_setup, test_cap_counts_running_not_finished,
               fixture_teardown);
    g_test_add("/subagent/cap-refuses-when-busy", Fixture, NULL,
               fixture_setup, test_cap_still_refuses_when_really_busy,
               fixture_teardown);
    g_test_add("/subagent/workspace/runs-in-workspace", Fixture, NULL,
               fixture_setup, test_job_runs_in_workspace,
               fixture_teardown);
    g_test_add("/subagent/workspace/bad-dir-fails", Fixture, NULL,
               fixture_setup, test_job_fails_loudly_on_bad_workspace,
               fixture_teardown);
    g_test_add("/subagent/ephemeral/ignores-workspace", Fixture, NULL,
               fixture_setup, test_ephemeral_ignores_workspace,
               fixture_teardown);
    g_test_add("/subagent/ephemeral/cleans-tempdir", Fixture, NULL,
               fixture_setup, test_ephemeral_cleans_up_its_tempdir,
               fixture_teardown);
    g_test_add("/subagent/ephemeral/default-uses-workspace", Fixture, NULL,
               fixture_setup, test_non_ephemeral_prompt_uses_workspace,
               fixture_teardown);

    g_test_add("/subagent/report/unfenced", Fixture, NULL,
               fixture_setup, test_report_does_not_fence_output,
               fixture_teardown);
    g_test_add("/subagent/report/markdown-output", Fixture, NULL,
               fixture_setup, test_report_survives_markdown_output,
               fixture_teardown);
    g_test_add("/subagent/report/no-html-injection", Fixture, NULL,
               fixture_setup, test_report_output_cannot_inject_html,
               fixture_teardown);
    g_test_add("/subagent/report/no-output", Fixture, NULL,
               fixture_setup, test_report_no_output, fixture_teardown);
    g_test_add("/subagent/report/truncation-keeps-tail", Fixture, NULL,
               fixture_setup, test_report_truncation_keeps_the_tail,
               fixture_teardown);

    return g_test_run();
}
