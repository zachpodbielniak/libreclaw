/*
 * fake-cli.h - A stand-in for a provider CLI, so a fixture's turns run
 *              nothing real (VENTURE #733)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Included (not compiled on its own) by the tests whose embedded LcApp
 * is configured for a CLI provider and whose messages start turns that
 * nothing in the test is about.  Without it, ai-glib looks the CLI up on
 * PATH, and on a machine with that CLI installed the test ran it: slow,
 * signed in or not, and its "AI call failed" landed in a later test with
 * warnings fatal.  `make test` puts a stand-in for every CLI first on
 * PATH (tests/cli-guard.sh), and fails a test that reaches one.
 *
 * fake_cli_install() writes DIR/bin/NAME, which says it is a stand-in on
 * stderr and exits 1 at once, and sets VARIABLE (the provider's own
 * override, e.g. GROK_PATH) to it.  ai-glib reads the variable in this
 * process when it spawns, so g_setenv() reaches it.  The turn then fails
 * quickly and the same way on every machine; a test that must not see
 * that failure as fatal installs fake_cli_failure_not_fatal() with
 * g_test_log_set_fatal_handler().
 *
 * Static functions only; the includer provides <libreclaw.h> first.
 */

#ifndef LC_TEST_FAKE_CLI_H
#define LC_TEST_FAKE_CLI_H

#include <glib/gstdio.h>
#include <string.h>

/* Writes DIR/bin/NAME and points VARIABLE at it.  Before any turn. */
static G_GNUC_UNUSED void
fake_cli_install(
    const gchar *dir,
    const gchar *variable,
    const gchar *name
){
    g_autofree gchar *bin = g_build_filename(dir, "bin", NULL);
    g_autofree gchar *path = g_build_filename(bin, name, NULL);
    g_autofree gchar *script = g_strdup_printf(
        "#!/bin/sh\n"
        "echo 'stand-in %s: no AI behind this test' >&2\n"
        "exit 1\n", name);

    g_assert_cmpint(g_mkdir_with_parents(bin, 0700), ==, 0);
    g_assert_true(g_file_set_contents(path, script, -1, NULL));
    g_assert_cmpint(g_chmod(path, 0700), ==, 0);
    g_setenv(variable, path, TRUE);
}

/*
 * A turn one test started may end in whichever test is running then: its
 * "AI call failed" (and the "Message processing failed" after it) is the
 * stand-in refusing, expected, and about no test.  Everything else that
 * is fatal stays fatal.  For g_test_log_set_fatal_handler().
 */
static G_GNUC_UNUSED gboolean
fake_cli_failure_not_fatal(
    const gchar    *log_domain,
    GLogLevelFlags  log_level,
    const gchar    *message,
    gpointer        user_data
){
    (void)log_domain;
    (void)user_data;

    if ((log_level & G_LOG_LEVEL_WARNING) == 0 || message == NULL)
        return TRUE;
    return strstr(message, "AI call failed") == NULL &&
           strstr(message, "Message processing failed") == NULL;
}

#endif /* LC_TEST_FAKE_CLI_H */
