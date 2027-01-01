/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-session-task.c - A task's turn runs with its id and in its cgroup
 */

#include "libreclaw.h"
#include <ai-glib.h>
#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/xattr.h>
#include <unistd.h>

#define SESSION_DIR_CLAUDE                                                     \
    "#!/bin/sh\n"                                                              \
    "echo ran >> \"$0.ran\"\n"                                                  \
    "cat > /dev/null\n"                                                        \
    "sd=\"${CLAWT_SESSION_DIR-unset}\"\n"                                      \
    "echo \"{\\\"type\\\":\\\"system\\\",\\\"subtype\\\":\\\"init\\\",\\\"session_id\\\":\\\"s-$$\\\"}\"\n" \
    "echo \"{\\\"type\\\":\\\"assistant\\\",\\\"message\\\":{\\\"content\\\":[{\\\"type\\\":\\\"text\\\",\\\"text\\\":\\\"$sd\\\"}]}}\"\n" \
    "echo \"{\\\"type\\\":\\\"result\\\",\\\"subtype\\\":\\\"success\\\",\\\"result\\\":\\\"$sd\\\",\\\"session_id\\\":\\\"s-$$\\\",\\\"usage\\\":{\\\"input_tokens\\\":1,\\\"output_tokens\\\":1}}\"\n"

#define FAKE_CLAUDE                                                            \
    "#!/bin/sh\n"                                                              \
    "echo ran >> \"$0.ran\"\n"                                                  \
    "cat > /dev/null\n"                                                        \
    "[ -e \"$0.hold\" ] && sleep 1000\n"                                        \
    "cg=$(sed -n 's/^0:://p' /proc/self/cgroup)\n"                             \
    "said=\"task=${CLAWTILLA_TASK_ID-unset} cg=$cg\"\n"                        \
    "echo \"{\\\"type\\\":\\\"system\\\",\\\"subtype\\\":\\\"init\\\",\\\"session_id\\\":\\\"s-$$\\\"}\"\n" \
    "echo \"{\\\"type\\\":\\\"assistant\\\",\\\"message\\\":{\\\"content\\\":[{\\\"type\\\":\\\"text\\\",\\\"text\\\":\\\"$said\\\"}]}}\"\n" \
    "echo \"{\\\"type\\\":\\\"result\\\",\\\"subtype\\\":\\\"success\\\",\\\"result\\\":\\\"$said\\\",\\\"session_id\\\":\\\"s-$$\\\",\\\"usage\\\":{\\\"input_tokens\\\":1,\\\"output_tokens\\\":1}}\"\n"

typedef struct {
    gchar            *dir;
    gchar            *cli;
    gchar            *old_path;
    LcSessionManager *mgr;
    LcSession        *session;
} Fixture;

static void
fixture_setup(Fixture *fx, gconstpointer data)
{
    g_autoptr(GError) error = NULL;

    (void)data;

    memset(fx, 0, sizeof(*fx));
    fx->dir = g_dir_make_tmp("lc-session-task-XXXXXX", &error);
    g_assert_no_error(error);

    fx->cli = g_build_filename(fx->dir, "claude", NULL);
    g_assert_true(g_file_set_contents(fx->cli, FAKE_CLAUDE, -1, NULL));
    g_assert_cmpint(g_chmod(fx->cli, 0700), ==, 0);

    fx->old_path = g_strdup(g_getenv("CLAUDE_CODE_PATH"));
    g_setenv("CLAUDE_CODE_PATH", fx->cli, TRUE);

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
    g_free(fx->cli);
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

static void
start_turn(Fixture *fx, Turn *turn, const gchar *task_id,
           const gchar *cgroup_dir)
{
    g_autoptr(LcInboundMessage) msg = NULL;

    msg = lc_inbound_message_new("clawtilla", "operator", "operator",
                                 "dm:chief:operator", NULL, "go on", 0);
    lc_inbound_message_set_task(msg, task_id, cgroup_dir);
    lc_session_process_message_async(fx->session, msg, NULL, on_turn_finish,
                                     turn);
}

static gboolean
wait_for(gboolean (*done)(gpointer), gpointer data, gint64 within_us)
{
    gint64 until = g_get_monotonic_time() + within_us;

    while (!done(data) && g_get_monotonic_time() < until) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
    }
    return done(data);
}

static gboolean
turn_is_done(gpointer data)
{
    return ((Turn *)data)->done;
}

static gchar *
finish_turn(Turn *turn, GError **error)
{
    gchar *said;

    g_assert_true(wait_for(turn_is_done, turn, 15 * G_USEC_PER_SEC));

    if (turn->error != NULL) {
        g_propagate_error(error, turn->error);
        return NULL;
    }
    said = g_strdup(lc_outbound_message_get_body(turn->out));
    lc_outbound_message_free(turn->out);
    return said;
}

static gchar *
run_turn(Fixture *fx, const gchar *task_id, const gchar *cgroup_dir,
         GError **error)
{
    Turn turn = { 0 };

    start_turn(fx, &turn, task_id, cgroup_dir);
    return finish_turn(&turn, error);
}

/*
 * A message rebuilt from a tracker row.  resume_apply() is what a
 * restart uses, so the restored flag is set there and not by the test.
 */
static gchar *
run_restored_full(Fixture *fx, const gchar *task_id, const gchar *cgroup,
                  const gchar *session_dir, gboolean expect_dir_drop,
                  GError **error)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autoptr(LcInboundMessage) msg = NULL;
    g_autofree gchar *tracked_id = NULL;
    GList *rows = NULL;
    Turn turn = { 0 };
    gchar *said;

    tracker = lc_message_tracker_new(NULL);
    tracked_id = lc_message_tracker_add_turn(
        tracker, "clawtilla:agent", NULL, "clawtilla", "dm:chief:operator",
        "operator", "go on", TRUE, FALSE, NULL, NULL, task_id, cgroup,
        session_dir);
    g_assert_nonnull(tracked_id);
    rows = lc_message_tracker_list(tracker);
    g_assert_cmpuint(g_list_length(rows), ==, 1);
    msg = lc_inbound_message_new("clawtilla", "operator", "operator",
                                 "dm:chief:operator", NULL, "go on", 0);
    lc_message_tracker_resume_apply(rows->data, msg);
    /*
     * After the tracker's own "Message tracked" line.  The warning is
     * the next LibreClaw warning, from the worker, and it is the whole
     * line: the id and the reason, not the path and not the text.
     */
    if (expect_dir_drop) {
        g_test_expect_message("LibreClaw", G_LOG_LEVEL_INFO,
                              "*message queued from*");
        g_test_expect_message("LibreClaw", G_LOG_LEVEL_INFO,
                              "*processing message*");
        g_test_expect_message(
            "LibreClaw", G_LOG_LEVEL_WARNING,
            "Resume '(none)': stored session directory is not used");
    }
    lc_session_process_message_async(fx->session, msg, NULL, on_turn_finish,
                                     &turn);
    said = finish_turn(&turn, error);
    if (expect_dir_drop)
        g_test_assert_expected_messages();
    g_list_free_full(rows, (GDestroyNotify)lc_tracked_message_free);
    return said;
}

static gchar *
run_restored(Fixture *fx, const gchar *task_id, const gchar *cgroup,
             const gchar *session_dir, GError **error)
{
    return run_restored_full(fx, task_id, cgroup, session_dir, FALSE, error);
}

static gboolean
cli_ran(Fixture *fx)
{
    g_autofree gchar *ran = g_strconcat(fx->cli, ".ran", NULL);

    return g_file_test(ran, G_FILE_TEST_EXISTS);
}

static gboolean
cli_ran_cb(gpointer data)
{
    return cli_ran(data);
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

/*
 * /proc/self/cgroup's path is absolute from the hierarchy root
 * ("/user.slice/..."). g_build_filename() drops every element before an
 * absolute one, so joining "/sys/fs/cgroup" with that path yields the
 * path itself. The test then looks for a directory that is not there,
 * skips, and never sees a child move. Same mistake ai-glib's cgroup
 * tests had before 0.18.3.
 */
static gchar *
cgroup_fs_dir(const gchar *proc_path)
{
    while (*proc_path == '/')
        proc_path++;
    if (*proc_path == '\0')
        return g_strdup("/sys/fs/cgroup");
    return g_build_filename("/sys/fs/cgroup", proc_path, NULL);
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

static gchar *
make_child_cgroup(gchar **name)
{
    g_autofree gchar *own = own_cgroup_relpath();
    g_autofree gchar *own_dir = NULL;
    g_autofree gchar *subtree_path = NULL;
    g_autofree gchar *subtree = NULL;
    gchar *dir;

    if (own == NULL) {
        g_test_skip("no cgroup v2 hierarchy");
        return NULL;
    }
    own_dir = cgroup_fs_dir(own);
    g_assert_true(g_str_has_prefix(own_dir, "/sys/fs/cgroup"));
    subtree_path = g_build_filename(own_dir, "cgroup.subtree_control", NULL);
    if (!g_file_get_contents(subtree_path, &subtree, NULL, NULL) ||
        g_strstrip(subtree)[0] != '\0') {
        g_test_skip("this cgroup cannot hold a child with a process in it");
        return NULL;
    }
    *name = g_strdup_printf("clawtilla-task-task-01a.%d",
                            (gint)getpid());
    dir = g_build_filename(own_dir, *name, NULL);
    if (g_mkdir(dir, 0755) != 0) {
        g_autofree gchar *why = g_strdup_printf(
            "cannot make a child cgroup: %s", g_strerror(errno));

        g_clear_pointer(name, g_free);
        g_free(dir);
        g_test_skip(why);
        return NULL;
    }
    return dir;
}

static void
end_cgroup(const gchar *dir)
{
    g_autofree gchar *kill_path = g_build_filename(dir, "cgroup.kill", NULL);
    gint fd;

    g_assert_cmpint(setxattr(dir, LC_TASK_CGROUP_ENDED_XATTR, "1", 1, 0), ==,
                    0);
    fd = open(kill_path, O_WRONLY | O_CLOEXEC);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, "1", 1), ==, 1);
    close(fd);
}

static void
remove_cgroup(const gchar *dir)
{
    gint64 until = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;

    while (g_rmdir(dir) != 0 && errno == EBUSY &&
           g_get_monotonic_time() < until)
        g_usleep(10 * 1000);
    g_assert_false(g_file_test(dir, G_FILE_TEST_EXISTS));
}

static void
test_task_turn_runs_in_its_cgroup(Fixture *fx, gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *own = own_cgroup_relpath();
    g_autofree gchar *name = NULL;
    g_autofree gchar *dir = make_child_cgroup(&name);
    g_autofree gchar *first = NULL;
    g_autofree gchar *second = NULL;
    g_autofree gchar *want_first = NULL;
    g_autofree gchar *want_second = NULL;

    (void)data;

    if (dir == NULL)
        return;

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
test_a_gone_cgroup_skips_the_turn(Fixture *fx, gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *missing = NULL;
    g_autofree gchar *said = NULL;

    (void)data;

    missing = g_build_filename(fx->dir, "no-such-cgroup", NULL);
    said = run_turn(fx, "task-01a", missing, &error);
    g_assert_null(said);
    g_assert_error(error, LC_ERROR, LC_ERROR_TASK_ENDED);
    g_assert_false(cli_ran(fx));
}

static void
test_a_directory_not_a_cgroup_fails_the_turn(Fixture *fx,
                                             gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *said = NULL;

    (void)data;

    said = run_turn(fx, "task-01a", fx->dir, &error);
    g_assert_null(said);
    g_assert_nonnull(error);
    g_assert_false(g_error_matches(error, LC_ERROR, LC_ERROR_TASK_ENDED));
    g_assert_nonnull(strstr(error->message, fx->dir));
    g_assert_false(cli_ran(fx));
}

static void
test_a_marked_cgroup_skips_the_turn(Fixture *fx, gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *name = NULL;
    g_autofree gchar *dir = make_child_cgroup(&name);
    g_autofree gchar *said = NULL;

    (void)data;

    if (dir == NULL)
        return;

    end_cgroup(dir);
    said = run_turn(fx, "task-01a", dir, &error);
    g_assert_null(said);
    g_assert_error(error, LC_ERROR, LC_ERROR_TASK_ENDED);
    g_assert_false(cli_ran(fx));

    remove_cgroup(dir);
}

static void
test_a_turn_ended_with_its_task_is_not_a_failure(Fixture *fx,
                                                 gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *name = NULL;
    g_autofree gchar *dir = make_child_cgroup(&name);
    g_autofree gchar *hold = NULL;
    g_autofree gchar *said = NULL;
    Turn turn = { 0 };

    (void)data;

    if (dir == NULL)
        return;

    hold = g_strconcat(fx->cli, ".hold", NULL);
    g_assert_true(g_file_set_contents(hold, "", 0, NULL));
    start_turn(fx, &turn, "task-01a", dir);
    g_assert_true(wait_for(cli_ran_cb, fx, 15 * G_USEC_PER_SEC));

    end_cgroup(dir);
    remove_cgroup(dir);
    said = finish_turn(&turn, &error);
    g_assert_null(said);
    g_assert_error(error, LC_ERROR, LC_ERROR_TASK_ENDED);
}

/* A stored path outside the hierarchy is not a cgroup, even if it exists. */
static void
test_restored_cgroup_outside_asks(Fixture *fx, gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *said = NULL;

    (void)data;

    said = run_restored(fx, "task-01a", fx->dir, NULL, &error);
    g_assert_null(said);
    g_assert_error(error, LC_ERROR, LC_ERROR_RESUME_HELD);
    g_assert_false(cli_ran(fx));
}

/* The leaf's task id is checked before the directory is opened. */
static void
test_restored_cgroup_wrong_id_asks(Fixture *fx, gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *said = NULL;

    (void)data;

    said = run_restored(fx, "task-01a",
                        "/sys/fs/cgroup/clawtilla-task-other-task", NULL,
                        &error);
    g_assert_null(said);
    g_assert_error(error, LC_ERROR, LC_ERROR_RESUME_HELD);
    g_assert_false(cli_ran(fx));
}

/* A cgroup that is not named after a task is not a task's. */
static void
test_restored_cgroup_unnamed_asks(Fixture *fx, gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *said = NULL;

    (void)data;

    /* Not there either: the name is judged first, or this had "ended". */
    said = run_restored(fx, "task-01a", "/sys/fs/cgroup/lc-no-such.slice",
                        NULL, &error);
    g_assert_null(said);
    g_assert_error(error, LC_ERROR, LC_ERROR_RESUME_HELD);
    g_assert_false(cli_ran(fx));
}

/* "." and ".." are refused as components, not followed. */
static void
test_restored_cgroup_dotdot_asks(Fixture *fx, gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *said = NULL;

    (void)data;

    said = run_restored(fx, "task-01a", "/sys/fs/cgroup/../../../etc", NULL,
                        &error);
    g_assert_null(said);
    g_assert_error(error, LC_ERROR, LC_ERROR_RESUME_HELD);
    g_assert_false(cli_ran(fx));
}

/* Gone, after the name checks, still means the task has ended. */
static void
test_restored_cgroup_missing_skips(Fixture *fx, gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *said = NULL;

    (void)data;

    said = run_restored(fx, "task-01a",
                        "/sys/fs/cgroup/clawtilla-task-task-01a", NULL,
                        &error);
    g_assert_null(said);
    g_assert_error(error, LC_ERROR, LC_ERROR_TASK_ENDED);
    g_assert_false(cli_ran(fx));
}

/* A link anywhere on the path is not a cgroup directory. */
static void
test_restored_cgroup_link_asks(Fixture *fx, gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *own = own_cgroup_relpath();
    g_autofree gchar *own_dir = NULL;
    g_autofree gchar *link = NULL;
    g_autofree gchar *said = NULL;
    gchar *why = NULL;

    (void)data;

    if (own == NULL) {
        g_test_skip("no cgroup v2 hierarchy");
        return;
    }
    own_dir = cgroup_fs_dir(own);
    link = g_build_filename(own_dir, "clawtilla-task-task-01a", NULL);
    if (symlink(fx->dir, link) != 0) {
        why = g_strdup_printf("cannot plant a cgroup link: %s",
                              g_strerror(errno));
        g_test_skip(why);
        g_free(why);
        return;
    }

    said = run_restored(fx, "task-01a", link, NULL, &error);
    g_unlink(link);
    g_assert_null(said);
    g_assert_error(error, LC_ERROR, LC_ERROR_RESUME_HELD);
    g_assert_false(cli_ran(fx));
}

/* A directory on the path that is not a cgroup v2 filesystem. */
static void
test_restored_cgroup_not_v2_asks(Fixture *fx, gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *own = own_cgroup_relpath();
    g_autofree gchar *own_dir = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *said = NULL;
    gchar *why = NULL;

    (void)data;

    if (own == NULL) {
        g_test_skip("no cgroup v2 hierarchy");
        return;
    }
    own_dir = cgroup_fs_dir(own);
    dir = g_build_filename(own_dir, "clawtilla-task-task-01a.2", NULL);
    if (g_mkdir(dir, 0755) != 0) {
        why = g_strdup_printf("cannot make a cgroup to cover: %s",
                              g_strerror(errno));
        g_test_skip(why);
        g_free(why);
        return;
    }
    if (mount("tmpfs", dir, "tmpfs", 0, NULL) != 0) {
        why = g_strdup_printf("cannot mount a non-cgroup filesystem: %s",
                              g_strerror(errno));
        g_rmdir(dir);
        g_test_skip(why);
        g_free(why);
        return;
    }

    said = run_restored(fx, "task-01a", dir, NULL, &error);
    umount(dir);
    g_rmdir(dir);
    g_assert_null(said);
    g_assert_error(error, LC_ERROR, LC_ERROR_RESUME_HELD);
    g_assert_false(cli_ran(fx));
}

/* The name carries the row's task id, so a real child cgroup is joined. */
static void
test_restored_cgroup_runs(Fixture *fx, gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *own = own_cgroup_relpath();
    g_autofree gchar *name = NULL;
    g_autofree gchar *dir = make_child_cgroup(&name);
    g_autofree gchar *said = NULL;
    g_autofree gchar *want = NULL;

    (void)data;

    if (dir == NULL)
        return;

    said = run_restored(fx, "task-01a", dir, NULL, &error);
    g_assert_no_error(error);
    want = g_strdup_printf("task=task-01a cg=%s/%s", own, name);
    g_assert_cmpstr(said, ==, want);
    g_assert_cmpint(g_rmdir(dir), ==, 0);
}

static void
use_session_dir_cli(Fixture *fx)
{
    g_assert_true(g_file_set_contents(fx->cli, SESSION_DIR_CLAUDE, -1, NULL));
    g_assert_cmpint(g_chmod(fx->cli, 0700), ==, 0);
}

/* Lexically inside the workspace, and a link to somewhere else. */
static void
test_restored_session_dir_link_is_dropped(Fixture *fx, gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *outside = NULL;
    g_autofree gchar *link = NULL;
    g_autofree gchar *said = NULL;

    (void)data;

    use_session_dir_cli(fx);
    outside = g_dir_make_tmp("lc-session-outside-XXXXXX", &error);
    g_assert_no_error(error);
    link = g_build_filename(fx->dir, "room-link", NULL);
    g_assert_cmpint(symlink(outside, link), ==, 0);

    said = run_restored_full(fx, NULL, NULL, link, TRUE, &error);
    g_unlink(link);
    g_rmdir(outside);
    g_assert_no_error(error);
    g_assert_cmpstr(said, ==, "unset");
}

/* Not inside the workspace at all. */
static void
test_restored_session_dir_outside_is_dropped(Fixture *fx, gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *outside = NULL;
    g_autofree gchar *said = NULL;

    (void)data;

    use_session_dir_cli(fx);
    outside = g_dir_make_tmp("lc-session-outside-XXXXXX", &error);
    g_assert_no_error(error);

    said = run_restored_full(fx, NULL, NULL, outside, TRUE, &error);
    g_rmdir(outside);
    g_assert_no_error(error);
    g_assert_cmpstr(said, ==, "unset");
}

/* An existing directory inside the workspace is still handed to the CLI. */
static void
test_restored_session_dir_inside_is_kept(Fixture *fx, gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *inside = NULL;
    g_autofree gchar *said = NULL;

    (void)data;

    use_session_dir_cli(fx);
    inside = g_build_filename(fx->dir, "room", NULL);
    g_assert_cmpint(g_mkdir(inside, 0700), ==, 0);

    said = run_restored(fx, NULL, NULL, inside, &error);
    g_rmdir(inside);
    g_assert_no_error(error);
    g_assert_cmpstr(said, ==, inside);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);
    g_unsetenv("CLAWTILLA_TASK_ID");
    g_unsetenv("CLAWT_SESSION_DIR");

    g_test_add("/session-task/task-id-only-in-a-task-turn", Fixture, NULL,
               fixture_setup, test_task_id_only_in_a_task_turn,
               fixture_teardown);
    g_test_add("/session-task/task-turn-runs-in-its-cgroup", Fixture, NULL,
               fixture_setup, test_task_turn_runs_in_its_cgroup,
               fixture_teardown);
    g_test_add("/session-task/a-gone-cgroup-skips-the-turn", Fixture, NULL,
               fixture_setup, test_a_gone_cgroup_skips_the_turn,
               fixture_teardown);
    g_test_add("/session-task/a-directory-not-a-cgroup-fails-the-turn",
               Fixture, NULL, fixture_setup,
               test_a_directory_not_a_cgroup_fails_the_turn,
               fixture_teardown);
    g_test_add("/session-task/a-marked-cgroup-skips-the-turn", Fixture, NULL,
               fixture_setup, test_a_marked_cgroup_skips_the_turn,
               fixture_teardown);
    g_test_add("/session-task/a-turn-ended-with-its-task-is-not-a-failure",
               Fixture, NULL, fixture_setup,
               test_a_turn_ended_with_its_task_is_not_a_failure,
               fixture_teardown);
    g_test_add("/session-task/restored-cgroup-outside-asks", Fixture, NULL,
               fixture_setup, test_restored_cgroup_outside_asks,
               fixture_teardown);
    g_test_add("/session-task/restored-cgroup-wrong-id-asks", Fixture, NULL,
               fixture_setup, test_restored_cgroup_wrong_id_asks,
               fixture_teardown);
    g_test_add("/session-task/restored-cgroup-unnamed-asks", Fixture, NULL,
               fixture_setup, test_restored_cgroup_unnamed_asks,
               fixture_teardown);
    g_test_add("/session-task/restored-cgroup-dotdot-asks", Fixture, NULL,
               fixture_setup, test_restored_cgroup_dotdot_asks,
               fixture_teardown);
    g_test_add("/session-task/restored-cgroup-missing-skips", Fixture, NULL,
               fixture_setup, test_restored_cgroup_missing_skips,
               fixture_teardown);
    g_test_add("/session-task/restored-cgroup-link-asks", Fixture, NULL,
               fixture_setup, test_restored_cgroup_link_asks,
               fixture_teardown);
    g_test_add("/session-task/restored-cgroup-not-v2-asks", Fixture, NULL,
               fixture_setup, test_restored_cgroup_not_v2_asks,
               fixture_teardown);
    g_test_add("/session-task/restored-cgroup-runs", Fixture, NULL,
               fixture_setup, test_restored_cgroup_runs, fixture_teardown);
    g_test_add("/session-task/restored-session-dir-link-is-dropped",
               Fixture, NULL, fixture_setup,
               test_restored_session_dir_link_is_dropped, fixture_teardown);
    g_test_add("/session-task/restored-session-dir-outside-is-dropped",
               Fixture, NULL, fixture_setup,
               test_restored_session_dir_outside_is_dropped, fixture_teardown);
    g_test_add("/session-task/restored-session-dir-inside-is-kept",
               Fixture, NULL, fixture_setup,
               test_restored_session_dir_inside_is_kept, fixture_teardown);

    return g_test_run();
}
