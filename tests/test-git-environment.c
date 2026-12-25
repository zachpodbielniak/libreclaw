/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-git-environment.c - Whom a host's git settings reach
 *
 * VENTURE #1030.  A host that confines an agent points git away from the
 * agent's own workspace: GIT_DIR and more in libreclaw's environment.  The
 * CLI of every turn has them as they are, and libreclaw's own git, which is
 * about its own checkout, does not go where they point.
 */

#include "libreclaw.h"
#include "util/lc-spawn.h"
#include <ai-glib.h>
#include <glib/gstdio.h>
#include <string.h>

static const struct { const gchar *name; const gchar *value; } git_env[] = {
    { "GIT_DIR", "/nowhere/empty.git" },
    { "GIT_CONFIG_GLOBAL", "/dev/null" },
    { "GIT_CONFIG_NOSYSTEM", "1" },
    { "GIT_CONFIG_COUNT", "1" },
    { "GIT_CONFIG_KEY_0", "core.fsmonitor" },
    { "GIT_CONFIG_VALUE_0", "false" },
    { "GIT_TERMINAL_PROMPT", "0" },
    { "GIT_OPTIONAL_LOCKS", "0" }
};

static void
on_done(GObject *source, GAsyncResult *result, gpointer data)
{
    g_autoptr(LcOutboundMessage) out = lc_session_process_message_finish(
        LC_SESSION(source), result, NULL);

    *(gboolean *)data = TRUE;
}

/* A turn of each kind on two CLIs; @data: streamed. */
static void
test_cli(gconstpointer data)
{
    static const struct { const gchar *type; const gchar *variable; } clis[] = {
        { "claude-code", "CLAUDE_CODE_PATH" }, { "grok-build", "GROK_PATH" } };
    g_autofree gchar *dir = g_dir_make_tmp("lc-git-env-XXXXXX", NULL);
    g_autofree gchar *cli = g_build_filename(dir, "cli", NULL);
    g_autofree gchar *seen = g_build_filename(dir, "seen", NULL);
    g_autofree gchar *script = g_strdup_printf(
        "#!/bin/sh\n/usr/bin/env > '%s'\ncat > /dev/null\nexit 1\n", seen);
    GLogLevelFlags fatal;
    guint c;
    guint i;

    /* The turn fails, and warns of it. */
    fatal = g_log_set_always_fatal(
        (GLogLevelFlags)(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL));
    g_assert_true(g_file_set_contents_full(cli, script, -1,
                                           G_FILE_SET_CONTENTS_NONE, 0700,
                                           NULL));
    for (c = 0; c < G_N_ELEMENTS(clis); c++) {
        g_autoptr(LcSession) session = NULL;
        g_autoptr(LcInboundMessage) msg = lc_inbound_message_new(
            "c", "peer", "peer", "room", NULL, "hello", 0);
        g_autofree gchar *text = NULL;
        g_auto(GStrv) lines = NULL;
        gboolean done = FALSE;

        g_setenv(clis[c].variable, cli, TRUE);
        session = lc_session_new("k", "sonnet", "sys", dir);
        lc_session_set_steps_enabled(session, data != NULL);
        lc_session_swap_cli_client(session, "m", clis[c].type);
        lc_session_process_message_async(session, msg, NULL, on_done, &done);
        while (!done)
            g_main_context_iteration(NULL, TRUE);
        g_unsetenv(clis[c].variable);

        g_assert_true(g_file_get_contents(seen, &text, NULL, NULL));
        g_unlink(seen);
        lines = g_strsplit(text, "\n", -1);
        for (i = 0; i < G_N_ELEMENTS(git_env); i++) {
            g_autofree gchar *line = g_strdup_printf("%s=%s", git_env[i].name,
                                                     git_env[i].value);

            g_assert_true(g_strv_contains((const gchar * const *)lines, line));
        }
    }
    g_unlink(cli);
    g_rmdir(dir);
    g_log_set_always_fatal(fatal);
}

/* git in the checkout is about the checkout. */
static void
test_own_checkout(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("lc-git-env-XXXXXX", NULL);
    g_autoptr(GSubprocessLauncher) launcher = lc_spawn_source_launcher_new(dir);
    g_autoptr(GSubprocess) child = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *out = NULL;

    child = g_subprocess_launcher_spawn(launcher, &error, "/bin/sh", "-c",
        "pwd -P; echo \"${GIT_DIR-none} $GIT_TERMINAL_PROMPT\"", NULL);
    g_assert_no_error(error);
    g_assert_true(g_subprocess_communicate_utf8(child, NULL, NULL, &out, NULL,
                                                &error));
    g_assert_no_error(error);
    g_assert_true(g_str_has_suffix(out, "\nnone 0\n"));
    g_assert_nonnull(strstr(out, "/lc-git-env-"));
    g_rmdir(dir);
}

gint
main(gint argc, gchar *argv[])
{
    guint i;

    /* Before any thread is there to read them. */
    for (i = 0; i < G_N_ELEMENTS(git_env); i++)
        g_setenv(git_env[i].name, git_env[i].value, TRUE);
    g_test_init(&argc, &argv, NULL);
    g_test_add_data_func("/git-environment/cli/plain", NULL, test_cli);
    g_test_add_data_func("/git-environment/cli/streamed", GINT_TO_POINTER(1),
                         test_cli);
    g_test_add_func("/git-environment/own-checkout", test_own_checkout);
    return g_test_run();
}
