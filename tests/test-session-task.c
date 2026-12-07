/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-session-task.c - A task's turn runs with its id and in its cgroup
 */

#include "libreclaw.h"
#include <ai-glib.h>
#include <errno.h>
#include <glib/gstdio.h>
#include <string.h>
#include <unistd.h>

#define FAKE_CLAUDE                                                            \
    "#!/bin/sh\n"                                                              \
    "cat > /dev/null\n"                                                        \
    "cg=$(sed -n 's/^0:://p' /proc/self/cgroup)\n"                             \
    "said=\"task=${CLAWTILLA_TASK_ID-unset} cg=$cg\"\n"                        \
    "echo \"{\\\"type\\\":\\\"system\\\",\\\"subtype\\\":\\\"init\\\",\\\"session_id\\\":\\\"s-$$\\\"}\"\n" \
    "echo \"{\\\"type\\\":\\\"assistant\\\",\\\"message\\\":{\\\"content\\\":[{\\\"type\\\":\\\"text\\\",\\\"text\\\":\\\"$said\\\"}]}}\"\n" \
    "echo \"{\\\"type\\\":\\\"result\\\",\\\"subtype\\\":\\\"success\\\",\\\"result\\\":\\\"$said\\\",\\\"session_id\\\":\\\"s-$$\\\",\\\"usage\\\":{\\\"input_tokens\\\":1,\\\"output_tokens\\\":1}}\"\n"

typedef struct {
    gchar            *dir;
    gchar            *old_path;
    LcSessionManager *mgr;
    LcSession        *session;
} Fixture;

static void
fixture_setup(Fixture *fx, gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *cli = NULL;

    (void)data;

    memset(fx, 0, sizeof(*fx));
    fx->dir = g_dir_make_tmp("lc-session-task-XXXXXX", &error);
    g_assert_no_error(error);

    cli = g_build_filename(fx->dir, "claude", NULL);
    g_assert_true(g_file_set_contents(cli, FAKE_CLAUDE, -1, NULL));
    g_assert_cmpint(g_chmod(cli, 0700), ==, 0);

    fx->old_path = g_strdup(g_getenv("CLAUDE_CODE_PATH"));
    g_setenv("CLAUDE_CODE_PATH", cli, TRUE);

    fx->mgr = lc_session_manager_new(10, -1, "sonnet", "sys", fx->dir);
    fx->session = lc_session_manager_get_or_create(fx->mgr, "clawtilla:agent");
    g_assert_nonnull(fx->session);
}

static void
fixture_teardown(Fixture *fx, gconstpointer data)
{
    g_autoptr(GDir) handle = NULL;
    const gchar *name;

    (void)data;

    g_clear_object(&fx->mgr);

    handle = g_dir_open(fx->dir, 0, NULL);
    while (handle != NULL && (name = g_dir_read_name(handle)) != NULL) {
        g_autofree gchar *path = g_build_filename(fx->dir, name, NULL);

        g_unlink(path);
    }
    g_rmdir(fx->dir);

    if (fx->old_path != NULL)
        g_setenv("CLAUDE_CODE_PATH", fx->old_path, TRUE);
    else
        g_unsetenv("CLAUDE_CODE_PATH");

    g_free(fx->old_path);
    g_free(fx->dir);
}

typedef struct {
    gboolean           done;
    LcOutboundMessage *out;
    GError            *error;
} Turn;

static void
on_turn_finish(GObject *source, GAsyncResult *result, gpointer data)
{
    Turn *turn = data;

    turn->out = lc_session_process_message_finish(LC_SESSION(source), result,
                                                  &turn->error);
    turn->done = TRUE;
}

static gchar *
run_turn(Fixture *fx, const gchar *task_id, const gchar *cgroup_dir,
         GError **error)
{
    g_autoptr(LcInboundMessage) msg = NULL;
    Turn turn = { 0 };
    gint64 start = g_get_monotonic_time();
    gchar *said;

    msg = lc_inbound_message_new("clawtilla", "operator", "operator",
                                 "dm:chief:operator", NULL, "go on", 0);
    lc_inbound_message_set_task(msg, task_id, cgroup_dir);
    lc_session_process_message_async(fx->session, msg, NULL, on_turn_finish,
                                     &turn);

    while (!turn.done && g_get_monotonic_time() - start < 15 * G_USEC_PER_SEC) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
    }
    g_assert_true(turn.done);

    if (turn.error != NULL) {
        g_propagate_error(error, turn.error);
        return NULL;
    }
    said = g_strdup(lc_outbound_message_get_body(turn.out));
    lc_outbound_message_free(turn.out);
    return said;
}

static gchar *
own_cgroup_relpath(void)
{
    g_autofree gchar *contents = NULL;
    g_auto(GStrv) lines = NULL;
    gsize i;

    if (!g_file_get_contents("/proc/self/cgroup", &contents, NULL, NULL))
        return NULL;

    lines = g_strsplit(contents, "\n", -1);
    for (i = 0; lines[i] != NULL; i++) {
        if (g_str_has_prefix(lines[i], "0::"))
            return g_strdup(lines[i] + 3);
    }
    return NULL;
}

static void
test_task_id_only_in_a_task_turn(Fixture *fx, gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *own = own_cgroup_relpath();
    g_autofree gchar *first = NULL;
    g_autofree gchar *second = NULL;
    g_autofree gchar *want_first = NULL;
    g_autofree gchar *want_second = NULL;

    (void)data;

    first = run_turn(fx, "task-01a", NULL, &error);
    g_assert_no_error(error);
    want_first = g_strdup_printf("task=task-01a cg=%s", own);
    g_assert_cmpstr(first, ==, want_first);

    second = run_turn(fx, NULL, NULL, &error);
    g_assert_no_error(error);
    want_second = g_strdup_printf("task=unset cg=%s", own);
    g_assert_cmpstr(second, ==, want_second);
}

static void
test_task_turn_runs_in_its_cgroup(Fixture *fx, gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *own = own_cgroup_relpath();
    g_autofree gchar *own_dir = NULL;
    g_autofree gchar *subtree_path = NULL;
    g_autofree gchar *subtree = NULL;
    g_autofree gchar *name = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *first = NULL;
    g_autofree gchar *second = NULL;
    g_autofree gchar *want_first = NULL;
    g_autofree gchar *want_second = NULL;

    (void)data;

    if (own == NULL) {
        g_test_skip("no cgroup v2 hierarchy");
        return;
    }
    own_dir = g_build_filename("/sys/fs/cgroup", own, NULL);
    subtree_path = g_build_filename(own_dir, "cgroup.subtree_control", NULL);
    if (!g_file_get_contents(subtree_path, &subtree, NULL, NULL) ||
        g_strstrip(subtree)[0] != '\0') {
        g_test_skip("this cgroup cannot hold a child with a process in it");
        return;
    }
    name = g_strdup_printf("lc-test-task-%d", (gint)getpid());
    dir = g_build_filename(own_dir, name, NULL);
    if (g_mkdir(dir, 0755) != 0) {
        g_autofree gchar *why = g_strdup_printf(
            "cannot make a child cgroup: %s", g_strerror(errno));

        g_test_skip(why);
        return;
    }

    first = run_turn(fx, "task-01a", dir, &error);
    g_assert_no_error(error);
    want_first = g_strdup_printf("task=task-01a cg=%s/%s", own, name);
    g_assert_cmpstr(first, ==, want_first);

    second = run_turn(fx, NULL, NULL, &error);
    g_assert_no_error(error);
    want_second = g_strdup_printf("task=unset cg=%s", own);
    g_assert_cmpstr(second, ==, want_second);

    g_assert_cmpint(g_rmdir(dir), ==, 0);
}

static void
test_missing_cgroup_fails_the_turn(Fixture *fx, gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *missing = NULL;
    g_autofree gchar *said = NULL;

    (void)data;

    missing = g_build_filename(fx->dir, "no-such-cgroup", NULL);
    said = run_turn(fx, "task-01a", missing, &error);
    g_assert_null(said);
    g_assert_nonnull(error);
    g_assert_nonnull(strstr(error->message, missing));
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);
    g_unsetenv("CLAWTILLA_TASK_ID");

    g_test_add("/session-task/task-id-only-in-a-task-turn", Fixture, NULL,
               fixture_setup, test_task_id_only_in_a_task_turn,
               fixture_teardown);
    g_test_add("/session-task/task-turn-runs-in-its-cgroup", Fixture, NULL,
               fixture_setup, test_task_turn_runs_in_its_cgroup,
               fixture_teardown);
    g_test_add("/session-task/missing-cgroup-fails-the-turn", Fixture, NULL,
               fixture_setup, test_missing_cgroup_fails_the_turn,
               fixture_teardown);

    return g_test_run();
}
