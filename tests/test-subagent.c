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

    g_assert_false(lc_subagent_status(agent,
                                      "no-such-job",
                                      &status,
                                      &err));
    g_assert_error(err, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_NOT_FOUND);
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

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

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
    g_test_add("/subagent/list-returns-all-ids", Fixture, NULL,
               fixture_setup, test_list_returns_all_ids, fixture_teardown);
    g_test_add("/subagent/reap-terminal-jobs", Fixture, NULL,
               fixture_setup, test_reap_terminal_jobs, fixture_teardown);
    g_test_add("/subagent/reap-respects-ttl", Fixture, NULL,
               fixture_setup, test_reap_respects_ttl, fixture_teardown);
    g_test_add("/subagent/max-concurrent-jobs", Fixture, NULL,
               fixture_setup, test_max_concurrent_jobs, fixture_teardown);
    g_test_add("/subagent/dispatch-rejects-empty-command", Fixture, NULL,
               fixture_setup, test_dispatch_rejects_empty_command,
               fixture_teardown);
    g_test_add("/subagent/cross-process-persistence", Fixture, NULL,
               fixture_setup, test_cross_process_persistence,
               fixture_teardown);
    g_test_add("/subagent/dead-when-pid-vanishes", Fixture, NULL,
               fixture_setup, test_dead_when_pid_vanishes, fixture_teardown);
    g_test_add_func("/subagent/status-to-string", test_status_to_string);

    return g_test_run();
}
